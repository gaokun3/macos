// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure freestanding read-only SLPI FastRPC apps_std VFS & GK3SVFS1 pack parser.
// Zero static mutable state, zero heap allocation, zero FP (-mgeneral-regs-only).
//
// Serves the pinned read-only sensor registry pack loaded via GaokunFirmwareFile.h
// from /private/var/db/gaokun-slpi/slpi-vfs.pack, stripping Windows trailing '\r'
// path segments per gaokun3/packages 0001-hexagonfs-strip-cr.patch.
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace gaokun::slpi_vfs {

inline constexpr char kPackPath[] = "/private/var/db/gaokun-slpi/slpi-vfs.pack";
inline constexpr uint32_t kPackBytes = 56672u;
inline constexpr uint8_t kPackSha256[32] = {
    0x92u, 0x99u, 0x33u, 0xe4u, 0x69u, 0x83u, 0x7au, 0xf0u,
    0x9bu, 0x6cu, 0x85u, 0xabu, 0xe0u, 0x93u, 0x1fu, 0x38u,
    0x52u, 0x90u, 0xeeu, 0xabu, 0x0du, 0xfcu, 0x9du, 0x3fu,
    0x1cu, 0xfdu, 0x1cu, 0xa8u, 0x12u, 0x8fu, 0x07u, 0xf3u,
};

inline constexpr uint32_t kPackVersion = 1u;
inline constexpr uint32_t kPackHeaderBytes = 64u;
inline constexpr uint32_t kPackEntryBytes = 16u;
inline constexpr uint32_t kPackMaxEntries = 256u;
inline constexpr uint32_t kMaxPathLen = 223u;
inline constexpr uint32_t kMaxFds = 32u;
inline constexpr uint32_t kMaxReadBytes = 40960u;

inline constexpr uint32_t kHandleLocalCtl = 0u;
inline constexpr uint32_t kHandleAppsStd = 1u;

inline constexpr uint32_t kAeeSuccess = 0u;
inline constexpr uint32_t kAeeEFailed = 1u;
inline constexpr uint32_t kAeeENoMemory = 2u;
inline constexpr uint32_t kAeeEBadParm = 14u;
inline constexpr uint32_t kAeeEUnsupported = 20u;
inline constexpr uint32_t kAeeENoSuchInterface = static_cast<uint32_t>(-5);

inline constexpr char kDefaultLibraryPath[] =
    "/usr/lib/qcom/adsp;/vendor/etc/sensors/config;/persist/sensors/registry/registry";

inline uint16_t rd16(const uint8_t *p) {
    return static_cast<uint16_t>(static_cast<uint16_t>(p[0]) |
                                 (static_cast<uint16_t>(p[1]) << 8));
}

inline uint32_t rd32(const uint8_t *p) {
    return static_cast<uint32_t>(rd16(p)) | (static_cast<uint32_t>(rd16(p + 2)) << 16);
}

inline uint64_t rd64(const uint8_t *p) {
    return static_cast<uint64_t>(rd32(p)) | (static_cast<uint64_t>(rd32(p + 4)) << 32);
}

inline void wr32(uint8_t *p, uint32_t v) {
    p[0] = static_cast<uint8_t>(v & 0xffu);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xffu);
    p[2] = static_cast<uint8_t>((v >> 16) & 0xffu);
    p[3] = static_cast<uint8_t>((v >> 24) & 0xffu);
}

inline void wr64(uint8_t *p, uint64_t v) {
    wr32(p, static_cast<uint32_t>(v & 0xffffffffu));
    wr32(p + 4, static_cast<uint32_t>(v >> 32));
}

inline bool isNormalizedPackPath(const char *p, uint32_t len) {
    if (!p || len < 2u || len > kMaxPathLen || p[0] != '/' || p[len - 1u] == '/') return false;
    uint32_t i = 0;
    while (i < len) {
        if (p[i] != '/') return false;
        ++i;
        uint32_t start = i;
        while (i < len && p[i] != '/') {
            const uint8_t ch = static_cast<uint8_t>(p[i]);
            if (ch < 32u || ch >= 127u) return false;
            ++i;
        }
        const uint32_t seg = i - start;
        if (seg == 0u) return false;
        if ((seg == 1u && p[start] == '.') ||
            (seg == 2u && p[start] == '.' && p[start + 1u] == '.')) return false;
    }
    return true;
}

// Strip all '\r' (Windows-built qcslpi8280.mbn appends '\r' to segments),
// resolve relative paths against baseDir, resolve '.' / '..', and canonicalize
// /system/vendor/... -> /vendor/... and /mnt/vendor/persist/... -> /persist/...
inline bool normalizePath(const char *baseDir, const char *rawPath, char *out, size_t outCap) {
    if (!rawPath || !out || outCap < 4u) return false;
    char tmp[256];
    size_t tp = 0;
    auto appendClean = [&](const char *s) -> bool {
        if (!s) return true;
        for (size_t i = 0; s[i]; ++i) {
            const uint8_t ch = static_cast<uint8_t>(s[i]);
            if (ch == '\r') continue;
            if (ch < 32u || ch >= 127u) return false;
            if (tp + 1u >= sizeof(tmp)) return false;
            tmp[tp++] = static_cast<char>(ch);
        }
        return true;
    };

    const char *p = rawPath;
    while (*p == '\r') ++p;
    if (*p != '/') {
        if (baseDir && baseDir[0]) {
            if (!appendClean(baseDir)) return false;
            if (tp > 0u && tmp[tp - 1u] != '/') {
                if (tp + 1u >= sizeof(tmp)) return false;
                tmp[tp++] = '/';
            }
        } else {
            tmp[tp++] = '/';
        }
    }
    if (!appendClean(p)) return false;
    tmp[tp] = '\0';

    const char *segs[24];
    size_t segLen[24];
    size_t nSeg = 0;
    size_t i = 0;
    while (tmp[i]) {
        while (tmp[i] == '/') ++i;
        if (!tmp[i]) break;
        const size_t start = i;
        while (tmp[i] && tmp[i] != '/') ++i;
        const size_t len = i - start;
        if (len == 1u && tmp[start] == '.') continue;
        if (len == 2u && tmp[start] == '.' && tmp[start + 1u] == '.') {
            if (nSeg > 0u) --nSeg;
            continue;
        }
        if (nSeg >= 24u) return false;
        segs[nSeg] = tmp + start;
        segLen[nSeg] = len;
        ++nSeg;
    }

    size_t drop = 0;
    if (nSeg >= 2u && segLen[0] == 6u && memcmp(segs[0], "system", 6) == 0 &&
        segLen[1] == 6u && memcmp(segs[1], "vendor", 6) == 0) {
        drop = 1u;
    } else if (nSeg >= 3u && segLen[0] == 3u && memcmp(segs[0], "mnt", 3) == 0 &&
               segLen[1] == 6u && memcmp(segs[1], "vendor", 6) == 0 &&
               segLen[2] == 7u && memcmp(segs[2], "persist", 7) == 0) {
        drop = 2u;
    }

    if (drop >= nSeg) {
        out[0] = '/';
        out[1] = '\0';
        return true;
    }

    size_t op = 0;
    for (size_t k = drop; k < nSeg; ++k) {
        if (op + 1u + segLen[k] + 1u > outCap) return false;
        out[op++] = '/';
        memcpy(out + op, segs[k], segLen[k]);
        op += segLen[k];
    }
    out[op] = '\0';
    return true;
}

struct FileView {
    const char *path = nullptr;
    const uint8_t *data = nullptr;
    uint32_t size = 0;
};

struct Pack {
    const uint8_t *bytes = nullptr;
    uint32_t totalBytes = 0;
    uint32_t entryCount = 0;
    uint32_t entriesOff = 0;
    uint32_t dataOff = 0;

    bool mounted() const { return bytes != nullptr && entryCount > 0u; }
    uint32_t count() const { return entryCount; }
    const uint8_t *payloadSha256() const { return mounted() ? (bytes + 32u) : nullptr; }

    void reset() {
        bytes = nullptr;
        totalBytes = 0;
        entryCount = 0;
        entriesOff = 0;
        dataOff = 0;
    }

    bool mount(const uint8_t *buf, uint32_t len) {
        reset();
        if (!buf || len < kPackHeaderBytes) return false;
        static constexpr uint8_t kMagic[8] = {'G', 'K', '3', 'S', 'V', 'F', 'S', '1'};
        if (memcmp(buf, kMagic, 8) != 0) return false;
        const uint32_t ver = rd32(buf + 8u);
        const uint32_t flags = rd32(buf + 12u);
        const uint32_t n = rd32(buf + 16u);
        const uint32_t eOff = rd32(buf + 20u);
        const uint32_t dOff = rd32(buf + 24u);
        const uint32_t total = rd32(buf + 28u);
        if (ver != kPackVersion || flags != 0u || total != len || eOff != kPackHeaderBytes) return false;
        if (n == 0u || n > kPackMaxEntries) return false;
        if (dOff < eOff + n * kPackEntryBytes || dOff > len) return false;

        const char *prevPath = nullptr;
        for (uint32_t i = 0; i < n; ++i) {
            const uint8_t *ent = buf + eOff + i * kPackEntryBytes;
            const uint32_t pOff = rd32(ent + 0u);
            const uint32_t pLen = rd32(ent + 4u);
            const uint32_t fOff = rd32(ent + 8u);
            const uint32_t fLen = rd32(ent + 12u);
            if (pLen == 0u || pLen > kMaxPathLen || pOff < dOff || pOff > len || pLen + 1u > len - pOff)
                return false;
            const char *path = reinterpret_cast<const char *>(buf + pOff);
            if (path[pLen] != '\0' || !isNormalizedPackPath(path, pLen)) return false;
            if (prevPath && strcmp(prevPath, path) >= 0) return false;
            prevPath = path;
            if (fLen == 0u) {
                if (fOff != 0u) return false;
            } else {
                if (fOff < dOff || fOff > len || fLen > len - fOff) return false;
            }
        }
        bytes = buf;
        totalBytes = len;
        entryCount = n;
        entriesOff = eOff;
        dataOff = dOff;
        return true;
    }

    FileView file(uint32_t idx) const {
        if (!mounted() || idx >= entryCount) return {};
        const uint8_t *ent = bytes + entriesOff + idx * kPackEntryBytes;
        const uint32_t pOff = rd32(ent + 0u);
        const uint32_t fOff = rd32(ent + 8u);
        const uint32_t fLen = rd32(ent + 12u);
        return {
            reinterpret_cast<const char *>(bytes + pOff),
            fLen ? (bytes + fOff) : nullptr,
            fLen,
        };
    }

    int findFile(const char *normPath) const {
        if (!mounted() || !normPath) return -1;
        uint32_t lo = 0, hi = entryCount;
        while (lo < hi) {
            const uint32_t mid = lo + ((hi - lo) >> 1);
            const char *cur = file(mid).path;
            const int cmp = strcmp(cur, normPath);
            if (cmp == 0) return static_cast<int>(mid);
            if (cmp < 0) lo = mid + 1u;
            else hi = mid;
        }
        return -1;
    }

    bool dirExists(const char *normPath) const {
        if (!mounted() || !normPath) return false;
        if (strcmp(normPath, "/") == 0) return true;
        const size_t len = strlen(normPath);
        for (uint32_t i = 0; i < entryCount; ++i) {
            const char *fp = file(i).path;
            if (strncmp(fp, normPath, len) == 0 && fp[len] == '/') return true;
        }
        return false;
    }

    // Yields deduplicated immediate child names under dirPath in sorted order.
    bool nextChild(const char *dirPath, uint32_t &cursor, char *outName, size_t outCap) const {
        if (!mounted() || !dirPath || !outName || outCap < 2u) return false;
        outName[0] = '\0';
        const bool isRoot = (strcmp(dirPath, "/") == 0);
        const size_t baseLen = isRoot ? 1u : strlen(dirPath);
        while (cursor < entryCount) {
            const uint32_t cur = cursor++;
            const char *fp = file(cur).path;
            const char *child = nullptr;
            if (isRoot) {
                if (fp[0] == '/' && fp[1]) child = fp + 1;
            } else if (strncmp(fp, dirPath, baseLen) == 0 && fp[baseLen] == '/') {
                child = fp + baseLen + 1u;
            }
            if (!child || !child[0]) continue;
            const char *slash = strchr(child, '/');
            const size_t clen = slash ? static_cast<size_t>(slash - child) : strlen(child);
            if (clen == 0u || clen >= outCap) continue;
            // Pack paths are sorted, so duplicates of an immediate child are contiguous.
            bool dup = false;
            for (uint32_t prev = 0; prev < cur; ++prev) {
                const char *pfp = file(prev).path;
                const char *pchild = nullptr;
                if (isRoot) {
                    if (pfp[0] == '/' && pfp[1]) pchild = pfp + 1;
                } else if (strncmp(pfp, dirPath, baseLen) == 0 && pfp[baseLen] == '/') {
                    pchild = pfp + baseLen + 1u;
                }
                if (!pchild) continue;
                const char *pslash = strchr(pchild, '/');
                const size_t plen = pslash ? static_cast<size_t>(pslash - pchild) : strlen(pchild);
                if (plen == clen && memcmp(pchild, child, clen) == 0) {
                    dup = true;
                    break;
                }
            }
            if (dup) continue;
            memcpy(outName, child, clen);
            outName[clen] = '\0';
            return true;
        }
        return false;
    }
};

struct IoBuf {
    const uint8_t *p = nullptr;
    uint32_t s = 0;
};

struct DecodedCall {
    IoBuf in[8]{};
    uint32_t outReq[8]{};
    uint32_t nIn = 0;
    uint32_t nOut = 0;
    bool hasOutReq = false;
};

// Decode FastRPC reverse-call packed input blob:
//   nIn times: [u32 len][pad-to-8 if len>0][len bytes]
//   optionally followed by nOut trailing [u32 outLen] values.
inline bool decodeInbufs(const uint8_t *src, uint32_t len, uint32_t nIn, uint32_t nOut, DecodedCall &out) {
    out = {};
    if (nIn > 8u || nOut > 8u) return false;
    if (!src && (nIn > 0u || len > 0u)) return false;
    uint32_t pos = 0;
    for (uint32_t i = 0; i < nIn; ++i) {
        if (pos + 4u > len) return false;
        const uint32_t sz = rd32(src + pos);
        pos += 4u;
        if (sz > 0u) {
            const uint32_t pad = (8u - (pos & 7u)) & 7u;
            if (pad > len - pos || sz > len - pos - pad) return false;
            pos += pad;
            out.in[i] = {src + pos, sz};
            pos += sz;
        } else {
            out.in[i] = {nullptr, 0u};
        }
    }
    out.nIn = nIn;
    out.nOut = nOut;
    if (nOut > 0u && pos + nOut * 4u <= len) {
        for (uint32_t j = 0; j < nOut; ++j) {
            out.outReq[j] = rd32(src + pos + j * 4u);
        }
        out.hasOutReq = true;
    }
    return true;
}

inline uint32_t encodeOutbufs(const IoBuf *bufs, uint32_t nBufs, uint8_t *dst, uint32_t cap) {
    if (!dst && nBufs > 0u) return 0u;
    uint32_t pos = 0;
    for (uint32_t i = 0; i < nBufs; ++i) {
        if (4u > cap - pos) return 0u;
        wr32(dst + pos, bufs[i].s);
        pos += 4u;
        if (bufs[i].s > 0u) {
            const uint32_t pad = (8u - (pos & 7u)) & 7u;
            if (pad > cap - pos || bufs[i].s > cap - pos - pad) return 0u;
            if (pad) {
                memset(dst + pos, 0, pad);
                pos += pad;
            }
            if (bufs[i].p) memcpy(dst + pos, bufs[i].p, bufs[i].s);
            else memset(dst + pos, 0, bufs[i].s);
            pos += bufs[i].s;
        }
    }
    return pos;
}

struct FdSlot {
    bool used = false;
    bool isDir = false;
    uint32_t fileIdx = 0;
    uint32_t pos = 0;
    uint32_t dirCursor = 0;
    uint32_t dirIno = 0;
    char dirPath[160]{};
};

struct SessionDiag {
    uint32_t revCalls = 0;
    uint32_t openOk = 0;
    uint32_t openFail = 0;
    uint32_t readCnt = 0;
    uint32_t dirCnt = 0;
    uint32_t statCnt = 0;
    uint32_t refusedCnt = 0;
    uint32_t unknownCnt = 0;
    char lastPath[64]{};
    char lastMiss[64]{};
};

struct StatInfo {
    uint64_t ino = 0;
    uint32_t mode = 0;
    uint32_t nlink = 1;
    uint64_t size = 0;
    bool isDir = false;
};

struct Session {
    const Pack *pack = nullptr;
    FdSlot fds[kMaxFds]{};
    SessionDiag diag{};

    void init(const Pack *p) {
        pack = p;
        memset(fds, 0, sizeof(fds));
        memset(&diag, 0, sizeof(diag));
    }

    static bool isCstr(const IoBuf &b) {
        return b.p != nullptr && b.s > 0u && b.p[b.s - 1u] == 0u;
    }

    static bool isWriteMode(const char *mode) {
        if (!mode || !mode[0]) return true;
        for (size_t i = 0; mode[i]; ++i) {
            const char c = mode[i];
            if (c == 'w' || c == 'a' || c == '+' || c == 'W' || c == 'A') return true;
        }
        return false;
    }

    static void recordTail(char (&dst)[64], const char *p) {
        if (!p) return;
        const size_t len = strlen(p);
        const char *tail = (len > 63u) ? (p + len - 63u) : p;
        const size_t copy = strlen(tail);
        memcpy(dst, tail, copy);
        dst[copy] = '\0';
    }

    int allocSlot() {
        for (uint32_t i = 1u; i < kMaxFds; ++i) {
            if (!fds[i].used) {
                memset(&fds[i], 0, sizeof(fds[i]));
                fds[i].used = true;
                return static_cast<int>(i);
            }
        }
        return -1;
    }

    // ---- Direct typed apps_std helpers ----
    uint32_t open(const char *rawPath, const char *mode, uint32_t &outFd,
                  const char *baseDir = "/usr/lib/qcom/adsp") {
        outFd = 0;
        if (!pack || !pack->mounted() || !rawPath || !mode) return kAeeEBadParm;
        if (isWriteMode(mode)) {
            diag.refusedCnt++;
            return kAeeEUnsupported;
        }
        char norm[kMaxPathLen + 1u];
        if (!normalizePath(baseDir, rawPath, norm, sizeof(norm))) return kAeeEFailed;
        recordTail(diag.lastPath, norm);
        const int idx = pack->findFile(norm);
        if (idx < 0) {
            diag.openFail++;
            recordTail(diag.lastMiss, norm);
            return kAeeEFailed;
        }
        const int fd = allocSlot();
        if (fd < 0) return kAeeENoMemory;
        fds[fd].isDir = false;
        fds[fd].fileIdx = static_cast<uint32_t>(idx);
        fds[fd].pos = 0;
        diag.openOk++;
        outFd = static_cast<uint32_t>(fd);
        return kAeeSuccess;
    }

    uint32_t openWithEnv(const char *envName, const char *rawPath, const char *mode, uint32_t &outFd) {
        const char *baseDir = "/usr/lib/qcom/adsp";
        if (envName && strcmp(envName, "ADSP_AVS_CFG_PATH") == 0) baseDir = "/vendor/etc/acdbdata";
        return open(rawPath, mode, outFd, baseDir);
    }

    uint32_t close(uint32_t fd) {
        if (fd == 0u || fd >= kMaxFds || !fds[fd].used || fds[fd].isDir) return kAeeEFailed;
        fds[fd].used = false;
        return kAeeSuccess;
    }

    uint32_t read(uint32_t fd, uint8_t *dst, uint32_t reqSz, uint32_t &outRead, uint32_t &outEof) {
        outRead = 0;
        outEof = 0;
        if (!pack || !pack->mounted() || fd == 0u || fd >= kMaxFds ||
            !fds[fd].used || fds[fd].isDir) return kAeeEFailed;
        const FileView vf = pack->file(fds[fd].fileIdx);
        const uint32_t avail = (fds[fd].pos < vf.size) ? (vf.size - fds[fd].pos) : 0u;
        const uint32_t n = (avail < reqSz) ? avail : reqSz;
        if (dst && reqSz > 0u) {
            if (n > 0u && vf.data) memcpy(dst, vf.data + fds[fd].pos, n);
            if (n < reqSz) memset(dst + n, 0, reqSz - n);
        }
        fds[fd].pos += n;
        outRead = n;
        outEof = (n < reqSz) ? 1u : 0u;
        diag.readCnt++;
        return kAeeSuccess;
    }

    uint32_t gets(uint32_t fd, uint8_t *dst, uint32_t cap, uint32_t &outEof) {
        outEof = 1u;
        if (!pack || !pack->mounted() || fd == 0u || fd >= kMaxFds ||
            !fds[fd].used || fds[fd].isDir || !dst || cap == 0u) return kAeeEFailed;
        const FileView vf = pack->file(fds[fd].fileIdx);
        if (fds[fd].pos >= vf.size) {
            dst[0] = 0;
            outEof = 1u;
            return kAeeSuccess;
        }
        uint32_t n = 0;
        while (fds[fd].pos < vf.size && n + 1u < cap) {
            const uint8_t ch = vf.data[fds[fd].pos++];
            dst[n++] = ch;
            if (ch == '\n') break;
        }
        dst[n] = 0;
        outEof = 0u;
        diag.readCnt++;
        return kAeeSuccess;
    }

    uint32_t seek(uint32_t fd, int32_t off, uint32_t whence) {
        if (!pack || !pack->mounted() || fd == 0u || fd >= kMaxFds ||
            !fds[fd].used || fds[fd].isDir) return kAeeEFailed;
        const int64_t sz = static_cast<int64_t>(pack->file(fds[fd].fileIdx).size);
        int64_t np = 0;
        if (whence == 0u) np = off;
        else if (whence == 1u) np = static_cast<int64_t>(fds[fd].pos) + off;
        else if (whence == 2u) np = sz + off;
        else return kAeeEBadParm;
        if (np < 0) np = 0;
        if (np > sz) np = sz;
        fds[fd].pos = static_cast<uint32_t>(np);
        return kAeeSuccess;
    }

    uint32_t tell(uint32_t fd, uint32_t &outPos) const {
        outPos = 0;
        if (fd == 0u || fd >= kMaxFds || !fds[fd].used || fds[fd].isDir) return kAeeEFailed;
        outPos = fds[fd].pos;
        return kAeeSuccess;
    }

    uint32_t flen(uint32_t fd, uint64_t &outLen) const {
        outLen = 0;
        if (!pack || !pack->mounted() || fd == 0u || fd >= kMaxFds ||
            !fds[fd].used || fds[fd].isDir) return kAeeEFailed;
        outLen = pack->file(fds[fd].fileIdx).size;
        return kAeeSuccess;
    }

    uint32_t rewind(uint32_t fd) {
        if (fd == 0u || fd >= kMaxFds || !fds[fd].used || fds[fd].isDir) return kAeeEFailed;
        fds[fd].pos = 0;
        return kAeeSuccess;
    }

    uint32_t feof(uint32_t fd, uint32_t &outEof) const {
        outEof = 1u;
        if (!pack || !pack->mounted() || fd == 0u || fd >= kMaxFds ||
            !fds[fd].used || fds[fd].isDir) return kAeeEFailed;
        outEof = (fds[fd].pos >= pack->file(fds[fd].fileIdx).size) ? 1u : 0u;
        return kAeeSuccess;
    }

    uint32_t stat(const char *rawPath, StatInfo &out, const char *baseDir = "/usr/lib/qcom/adsp") {
        out = {};
        if (!pack || !pack->mounted() || !rawPath) return kAeeEFailed;
        char norm[kMaxPathLen + 1u];
        if (!normalizePath(baseDir, rawPath, norm, sizeof(norm))) return kAeeEFailed;
        const int idx = pack->findFile(norm);
        const bool isDir = (idx < 0) && pack->dirExists(norm);
        if (idx < 0 && !isDir) {
            recordTail(diag.lastMiss, norm);
            return kAeeEFailed;
        }
        out.isDir = isDir;
        out.ino = (idx >= 0) ? static_cast<uint64_t>(idx + 10) : 2ULL;
        out.mode = isDir ? 0040555u : 0100444u;
        out.nlink = 1u;
        out.size = (idx >= 0) ? static_cast<uint64_t>(pack->file(static_cast<uint32_t>(idx)).size) : 0ULL;
        diag.statCnt++;
        return kAeeSuccess;
    }

    bool fileExists(const char *rawPath, const char *baseDir = "/usr/lib/qcom/adsp") const {
        if (!pack || !pack->mounted() || !rawPath) return false;
        char norm[kMaxPathLen + 1u];
        if (!normalizePath(baseDir, rawPath, norm, sizeof(norm))) return false;
        return pack->findFile(norm) >= 0 || pack->dirExists(norm);
    }

    uint32_t opendir(const char *rawPath, uint64_t &outDirHandle) {
        outDirHandle = 0;
        if (!pack || !pack->mounted() || !rawPath) return kAeeEFailed;
        char norm[160];
        if (!normalizePath("/", rawPath, norm, sizeof(norm)) || !pack->dirExists(norm)) {
            recordTail(diag.lastMiss, rawPath);
            return kAeeEFailed;
        }
        const int fd = allocSlot();
        if (fd < 0) return kAeeENoMemory;
        fds[fd].isDir = true;
        const size_t nlen = strlen(norm);
        memcpy(fds[fd].dirPath, norm, nlen + 1u);
        fds[fd].dirCursor = 0;
        fds[fd].dirIno = 0;
        diag.dirCnt++;
        outDirHandle = static_cast<uint64_t>(fd);
        return kAeeSuccess;
    }

    uint32_t closedir(uint64_t dh) {
        if (dh == 0ULL || dh >= kMaxFds || !fds[dh].used || !fds[dh].isDir) return kAeeEFailed;
        fds[dh].used = false;
        return kAeeSuccess;
    }

    uint32_t readdir(uint64_t dh, char (&outName)[255], uint32_t &outIno, uint32_t &outEof) {
        outName[0] = '\0';
        outIno = 0;
        outEof = 1u;
        if (!pack || !pack->mounted() || dh == 0ULL || dh >= kMaxFds ||
            !fds[dh].used || !fds[dh].isDir) return kAeeEFailed;
        if (pack->nextChild(fds[dh].dirPath, fds[dh].dirCursor, outName, sizeof(outName))) {
            outIno = ++fds[dh].dirIno;
            outEof = 0u;
        }
        return kAeeSuccess;
    }

    // ---- Complete FastRPC adsp_listener_next2 reverse-call wire dispatcher ----
    void dispatchReverse(uint32_t handle, uint32_t sc,
                         const uint8_t *inEnc, uint32_t inEncLen,
                         uint8_t *outEnc, uint32_t outEncCap,
                         uint8_t *readScratch, uint32_t readScratchCap,
                         uint32_t &outRes, uint32_t &outEncLen) {
        diag.revCalls++;
        outRes = kAeeEUnsupported;
        outEncLen = 0;

        uint32_t method = (sc >> 24) & 0x1fu;
        const uint32_t nIn = (sc >> 16) & 0xffu;
        const uint32_t nOut = (sc >> 8) & 0xffu;
        DecodedCall call{};
        if (!decodeInbufs(inEnc, inEncLen, nIn, nOut, call)) {
            outRes = kAeeEBadParm;
            return;
        }
        if (method == 31u && nIn > 0u && call.in[0].p && call.in[0].s >= 4u) {
            method = rd32(call.in[0].p);
        }

        auto emitOut = [&](const IoBuf *ob, uint32_t count) {
            if (count == 0u) return;
            const uint32_t written = encodeOutbufs(ob, count, outEnc, outEncCap);
            if (written == 0u) {
                outRes = kAeeENoMemory;
                outEncLen = 0u;
            } else {
                outEncLen = written;
            }
        };

        // Handle 0: localctl (remotectl_open / close)
        if (handle == kHandleLocalCtl) {
            if (method == 0u && nIn >= 2u && call.in[0].p && call.in[0].s >= 8u && isCstr(call.in[1])) {
                const char *name = reinterpret_cast<const char *>(call.in[1].p);
                uint32_t errCap = rd32(call.in[0].p + 4u);
                if (call.hasOutReq && nOut >= 2u && call.outReq[1] < errCap) errCap = call.outReq[1];
                if (errCap > 512u) errCap = 512u;
                uint8_t retHdr[8]{};
                if (strcmp(name, "apps_std") == 0) {
                    wr32(retHdr + 0u, kHandleAppsStd);
                    wr32(retHdr + 4u, 0u);
                    outRes = kAeeSuccess;
                } else {
                    wr32(retHdr + 0u, 0u);
                    wr32(retHdr + 4u, kAeeENoSuchInterface);
                    outRes = kAeeENoSuchInterface;
                    diag.unknownCnt++;
                }
                const IoBuf ob[2] = {{retHdr, 8u}, {nullptr, errCap}};
                emitOut(ob, nOut >= 2u ? 2u : nOut);
                return;
            }
            if (method == 1u && nIn >= 1u && call.in[0].p && call.in[0].s >= 4u) {
                uint32_t errCap = rd32(call.in[0].p);
                if (errCap > 512u) errCap = 512u;
                uint8_t z4[4]{};
                const IoBuf ob[2] = {{z4, 4u}, {nullptr, errCap}};
                outRes = kAeeSuccess;
                emitOut(ob, nOut >= 2u ? 2u : nOut);
                return;
            }
            diag.unknownCnt++;
            return;
        }

        if (handle != kHandleAppsStd) {
            diag.unknownCnt++;
            return;
        }

        switch (method) {
        case 0u: { // fopen(name, mode) -> fd
            if (nIn < 3u || !isCstr(call.in[1]) || !isCstr(call.in[2])) { outRes = kAeeEBadParm; return; }
            uint32_t fd = 0;
            outRes = open(reinterpret_cast<const char *>(call.in[1].p),
                          reinterpret_cast<const char *>(call.in[2].p), fd);
            if (outRes == kAeeSuccess) {
                uint8_t b[4];
                wr32(b, fd);
                const IoBuf ob[1] = {{b, 4u}};
                emitOut(ob, 1u);
            }
            return;
        }
        case 19u: // fopen_with_env(env, delim, name, mode) -> fd
        case 36u: { // fopen_with_env2
            if (nIn < 5u || !isCstr(call.in[3]) || !isCstr(call.in[4])) { outRes = kAeeEBadParm; return; }
            const char *envName = isCstr(call.in[1]) ? reinterpret_cast<const char *>(call.in[1].p) : nullptr;
            uint32_t fd = 0;
            outRes = openWithEnv(envName,
                                 reinterpret_cast<const char *>(call.in[3].p),
                                 reinterpret_cast<const char *>(call.in[4].p), fd);
            if (outRes == kAeeSuccess) {
                uint8_t b[4];
                wr32(b, fd);
                const IoBuf ob[1] = {{b, 4u}};
                emitOut(ob, 1u);
            }
            return;
        }
        case 2u: // fflush
        case 14u: // clearerr
        case 15u: // print_string
        case 17u: // setenv
        case 18u: // unsetenv
        case 23u: { // fsync
            uint8_t z4[4]{};
            outRes = kAeeSuccess;
            if (method == 2u && nOut > 0u) {
                const IoBuf ob[1] = {{z4, 4u}};
                emitOut(ob, 1u);
            }
            return;
        }
        case 3u: { // fclose(fd)
            if (nIn < 1u || !call.in[0].p || call.in[0].s < 4u) { outRes = kAeeEBadParm; return; }
            outRes = close(rd32(call.in[0].p));
            return;
        }
        case 4u: { // fread(fd, reqSz) -> {bytesRead, bEOF}, buf[reqSz]
            if (nIn < 1u || !call.in[0].p || call.in[0].s < 8u) { outRes = kAeeEBadParm; return; }
            const uint32_t fd = rd32(call.in[0].p);
            uint32_t reqSz = rd32(call.in[0].p + 4u);
            if (call.hasOutReq && nOut >= 2u && call.outReq[1] < reqSz) reqSz = call.outReq[1];
            const uint32_t cap = (readScratchCap < kMaxReadBytes) ? readScratchCap : kMaxReadBytes;
            if (reqSz > cap) reqSz = cap;
            if (reqSz > 0u && !readScratch) { outRes = kAeeENoMemory; return; }
            uint32_t nRead = 0, eof = 0;
            outRes = read(fd, readScratch, reqSz, nRead, eof);
            if (outRes == kAeeSuccess) {
                uint8_t hdr[8];
                wr32(hdr + 0u, nRead);
                wr32(hdr + 4u, eof);
                const IoBuf ob[2] = {{hdr, 8u}, {readScratch, reqSz}};
                emitOut(ob, 2u);
            }
            return;
        }
        case 5u: // fwrite (read-only VFS)
        case 24u: // fremove
        case 30u: // rmdir
        case 32u: // ftrunc
        case 33u: { // frename
            diag.refusedCnt++;
            outRes = kAeeEUnsupported;
            return;
        }
        case 8u: { // ftell(fd) -> pos32
            if (nIn < 1u || !call.in[0].p || call.in[0].s < 4u) { outRes = kAeeEBadParm; return; }
            uint32_t pos = 0;
            outRes = tell(rd32(call.in[0].p), pos);
            if (outRes == kAeeSuccess) {
                uint8_t b[4];
                wr32(b, pos);
                const IoBuf ob[1] = {{b, 4u}};
                emitOut(ob, 1u);
            }
            return;
        }
        case 9u: { // fseek(fd, off, whence)
            if (nIn < 1u || !call.in[0].p || call.in[0].s < 12u) { outRes = kAeeEBadParm; return; }
            outRes = seek(rd32(call.in[0].p), static_cast<int32_t>(rd32(call.in[0].p + 4u)),
                          rd32(call.in[0].p + 8u));
            return;
        }
        case 10u: { // flen(fd) -> len64
            if (nIn < 1u || !call.in[0].p || call.in[0].s < 4u) { outRes = kAeeEBadParm; return; }
            uint64_t len64 = 0;
            outRes = flen(rd32(call.in[0].p), len64);
            if (outRes == kAeeSuccess) {
                uint8_t b[8];
                wr64(b, len64);
                const IoBuf ob[1] = {{b, 8u}};
                emitOut(ob, 1u);
            }
            return;
        }
        case 11u: { // rewind(fd)
            if (nIn < 1u || !call.in[0].p || call.in[0].s < 4u) { outRes = kAeeEBadParm; return; }
            outRes = rewind(rd32(call.in[0].p));
            return;
        }
        case 12u: { // feof(fd) -> u32
            if (nIn < 1u || !call.in[0].p || call.in[0].s < 4u) { outRes = kAeeEBadParm; return; }
            uint32_t eof = 0;
            outRes = feof(rd32(call.in[0].p), eof);
            if (outRes == kAeeSuccess) {
                uint8_t b[4];
                wr32(b, eof);
                const IoBuf ob[1] = {{b, 4u}};
                emitOut(ob, 1u);
            }
            return;
        }
        case 13u: { // ferror(fd) -> 0
            if (nIn < 1u || !call.in[0].p || call.in[0].s < 4u) { outRes = kAeeEBadParm; return; }
            uint32_t pos = 0;
            outRes = tell(rd32(call.in[0].p), pos);
            if (outRes == kAeeSuccess) {
                uint8_t z4[4]{};
                const IoBuf ob[1] = {{z4, 4u}};
                emitOut(ob, 1u);
            }
            return;
        }
        case 16u: { // getenv(name) -> lenReq32, valBuf
            if (nIn < 2u || !isCstr(call.in[1])) { outRes = kAeeEBadParm; return; }
            const char *en = reinterpret_cast<const char *>(call.in[1].p);
            const char *val = nullptr;
            if (strcmp(en, "ADSP_LIBRARY_PATH") == 0 || strcmp(en, "DSP_LIBRARY_PATH") == 0) {
                val = kDefaultLibraryPath;
            } else if (strcmp(en, "ADSP_AVS_CFG_PATH") == 0) {
                val = "/vendor/etc/acdbdata";
            }
            if (!val) {
                outRes = static_cast<uint32_t>(-1);
                return;
            }
            const uint32_t vlen = static_cast<uint32_t>(strlen(val) + 1u);
            uint32_t outCap = (call.hasOutReq && nOut >= 2u) ? call.outReq[1] : vlen;
            const uint32_t maxCap = (readScratch && readScratchCap > 0u)
                                        ? ((readScratchCap < kMaxReadBytes) ? readScratchCap : kMaxReadBytes)
                                        : 0u;
            if (outCap > maxCap) outCap = maxCap;
            if (outCap > 0u) {
                memset(readScratch, 0, outCap);
                const uint32_t copy = (vlen < outCap) ? vlen : outCap;
                memcpy(readScratch, val, copy);
                readScratch[outCap - 1u] = 0;
            }
            uint8_t req4[4];
            wr32(req4, vlen);
            const IoBuf ob[2] = {{req4, 4u}, {readScratch, outCap}};
            outRes = kAeeSuccess;
            emitOut(ob, nOut >= 2u ? 2u : 1u);
            return;
        }
        case 20u: { // fgets(fd, cap) -> bEOF32, buf[cap]
            if (nIn < 1u || !call.in[0].p || call.in[0].s < 8u) { outRes = kAeeEBadParm; return; }
            const uint32_t fd = rd32(call.in[0].p);
            uint32_t reqCap = rd32(call.in[0].p + 4u);
            if (call.hasOutReq && nOut >= 2u && call.outReq[1] < reqCap) reqCap = call.outReq[1];
            const uint32_t cap = (readScratchCap < kMaxReadBytes) ? readScratchCap : kMaxReadBytes;
            if (reqCap > cap) reqCap = cap;
            if (reqCap == 0u || !readScratch) { outRes = kAeeEBadParm; return; }
            memset(readScratch, 0, reqCap);
            uint32_t eof = 1u;
            outRes = gets(fd, readScratch, reqCap, eof);
            if (outRes == kAeeSuccess) {
                uint8_t hdr[4];
                wr32(hdr, eof);
                const IoBuf ob[2] = {{hdr, 4u}, {readScratch, reqCap}};
                emitOut(ob, 2u);
            }
            return;
        }
        case 22u: { // fileExists(path) -> u8
            if (nIn < 2u || !isCstr(call.in[1])) { outRes = kAeeEBadParm; return; }
            uint8_t ex = fileExists(reinterpret_cast<const char *>(call.in[1].p)) ? 1u : 0u;
            const IoBuf ob[1] = {{&ex, 1u}};
            outRes = kAeeSuccess;
            emitOut(ob, 1u);
            return;
        }
        case 26u: { // opendir(path) -> dir64
            if (nIn < 2u || !isCstr(call.in[1])) { outRes = kAeeEBadParm; return; }
            uint64_t dh = 0;
            outRes = opendir(reinterpret_cast<const char *>(call.in[1].p), dh);
            if (outRes == kAeeSuccess) {
                uint8_t b[8];
                wr64(b, dh);
                const IoBuf ob[1] = {{b, 8u}};
                emitOut(ob, 1u);
            }
            return;
        }
        case 27u: { // closedir(dir64)
            if (nIn < 1u || !call.in[0].p || call.in[0].s < 8u) { outRes = kAeeEBadParm; return; }
            outRes = closedir(rd64(call.in[0].p));
            return;
        }
        case 28u: { // readdir(dir64) -> dirent[264]
            if (nIn < 1u || !call.in[0].p || call.in[0].s < 8u) { outRes = kAeeEBadParm; return; }
            char name[255];
            uint32_t ino = 0, eof = 1u;
            outRes = readdir(rd64(call.in[0].p), name, ino, eof);
            if (outRes == kAeeSuccess) {
                uint8_t dirent[264]{};
                if (!eof) {
                    wr32(dirent + 0u, ino);
                    const size_t nlen = strlen(name);
                    memcpy(dirent + 4u, name, nlen + 1u);
                }
                wr32(dirent + 260u, eof);
                const IoBuf ob[1] = {{dirent, sizeof(dirent)}};
                emitOut(ob, 1u);
            }
            return;
        }
        case 29u: { // mkdir: allow existing directories only
            if (nIn < 2u || !isCstr(call.in[1])) { outRes = kAeeEBadParm; return; }
            char norm[160];
            if (pack && pack->mounted() &&
                normalizePath("/", reinterpret_cast<const char *>(call.in[1].p), norm, sizeof(norm)) &&
                pack->dirExists(norm)) {
                outRes = kAeeSuccess;
            } else {
                diag.refusedCnt++;
                outRes = kAeeEUnsupported;
            }
            return;
        }
        case 31u: { // stat(path) -> stat[96]
            if (nIn < 2u || !isCstr(call.in[1])) { outRes = kAeeEBadParm; return; }
            StatInfo st{};
            outRes = stat(reinterpret_cast<const char *>(call.in[1].p), st);
            if (outRes == kAeeSuccess) {
                uint8_t raw[96]{};
                wr64(raw + 16u, st.ino);
                wr32(raw + 24u, st.mode);
                wr32(raw + 28u, st.nlink);
                wr64(raw + 40u, st.size);
                const IoBuf ob[1] = {{raw, sizeof(raw)}};
                emitOut(ob, 1u);
            }
            return;
        }
        default:
            diag.unknownCnt++;
            outRes = kAeeEUnsupported;
            return;
        }
    }
};

} // namespace gaokun::slpi_vfs
