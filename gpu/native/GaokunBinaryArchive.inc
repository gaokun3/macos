#include <os/lock.h>
static os_unfair_lock gGkBinaryArchiveLock = OS_UNFAIR_LOCK_INIT;
// SPDX-License-Identifier: BSD-2-Clause-Patent
// Included after the NMV2BinaryArchive interface. The inner record is the
// exact AIR disk-cache payload, including compiler revision and checksum.
#if !NM_V2_HAS_AIR_CACHE
#error A690 binary archives require the AIR cache codec
#endif
extern "C" NmAirCacheStatus gk_air_encode(const NmAirCacheKey *, const NmAirCompiledShader *,
                                          std::vector<uint8_t> &);
extern "C" NmAirCacheStatus gk_air_decode(const uint8_t *, size_t, uint32_t,
                                          const NmAirCacheKey *, NmAirCompiledShader *);

namespace gkarchive {
constexpr uint32_t chip = 0x06090000u, maxEntries = 65536;
constexpr NSUInteger limit = 256u << 20;
constexpr uint8_t magic[] = {'G','K','I','R','3',1,0,0};
using Entries = NSMutableDictionary<NSData *, NSData *>;

static bool decode(NSData *data, const NmAirCacheKey &key, NmAirCompiledShader *out) {
    return data && gk_air_decode((const uint8_t *)data.bytes, data.length, chip, &key, out)
                   == NM_AIR_CACHE_HIT;
}

static BOOL fail(NSError **error, NSString *why) {
    if (error) *error = nm_make_error(NM_V2_ERR_INVALID_ARG, why);
    return NO;
}

// A pipeline build resolves linked functions, constants and specialization
// before computing the AIR key. Keep the scope local to that synchronous
// build, including calls made from async pipeline worker threads.
struct Build;
static thread_local Build *current;
struct Build {
    Build *previous;
    NSArray *sources;
    Entries *pending;
    bool strict;
    bool failed = false;

    Build(NSArray *archives, MTLPipelineOption options, Entries *output = nil)
        : previous(current), sources([archives copy]), pending(output),
          strict((options & MTLPipelineOptionFailOnBinaryArchiveMiss) != 0) {
        current = this;
    }
    ~Build() {
        if (previous && pending && previous->pending == pending) previous->failed |= failed;
        current = previous;
    }
    bool active() const { return strict || pending || sources.count; }
    bool lookup(const NmAirCacheKey &key, NmAirCompiledShader *out) {
        NSData *k = [NSData dataWithBytes:key.bytes length:sizeof key.bytes];
        for (NMV2BinaryArchive *archive in sources) {
            if (![archive isKindOfClass:[NMV2BinaryArchive class]]) continue;
            NSData *data;
            { os_unfair_lock_lock(&gGkBinaryArchiveLock); data = archive->_gkEntries[k]; os_unfair_lock_unlock(&gGkBinaryArchiveLock); }
            if (decode(data, key, out)) return true;
        }
        return false;
    }
    void capture(const NmAirCacheKey &key, const NmAirCompiledShader *shader) {
        if (!pending) return;
        std::vector<uint8_t> bytes;
        if (gk_air_encode(&key, shader, bytes) != NM_AIR_CACHE_STORED || bytes.size() > limit) {
            failed = true;
            return;
        }
        NSData *k = [NSData dataWithBytes:key.bytes length:sizeof key.bytes];
        pending[k] = [NSData dataWithBytes:bytes.data() length:bytes.size()];
    }
};

static BOOL add(NMV2BinaryArchive *archive, id descriptor, bool render, NSError **error) {
    if (!descriptor || !archive->_device) return fail(error, @"Missing pipeline or device");
    Entries *pending = [NSMutableDictionary dictionary];
    Build build(nil, MTLPipelineOptionNone, pending);
    if (render) {
        if (![archive->_device newRenderPipelineStateWithDescriptor:descriptor error:error]) return NO;
    } else {
        if (![archive->_device newComputePipelineStateWithDescriptor:descriptor
              options:MTLPipelineOptionNone reflection:nullptr error:error]) return NO;
    }
    if (build.failed || !pending.count) return fail(error, @"No archivable A690 AIR binary");
    { os_unfair_lock_lock(&gGkBinaryArchiveLock); [archive->_gkEntries addEntriesFromDictionary:pending]; os_unfair_lock_unlock(&gGkBinaryArchiveLock); }
    return YES;
}

static BOOL load(NMV2BinaryArchive *archive, NSURL *url, NSError **error) {
    archive->_gkEntries = [NSMutableDictionary dictionary];
    if (!url) return YES;
    NSNumber *size = nil;
    if (!url.isFileURL || ![url getResourceValue:&size forKey:NSURLFileSizeKey error:error] ||
        size.unsignedLongLongValue > limit) return fail(error, @"Invalid A690 archive URL or size");
    NSData *file = [NSData dataWithContentsOfURL:url options:0 error:error];
    if (!file) return NO;
    auto bad = [=]() { return fail(error, @"Corrupt or incompatible A690 binary archive"); };
    if (file.length < 12 || file.length > limit || memcmp(file.bytes, magic, 8)) return bad();
    const auto *p = (const uint8_t *)file.bytes;
    uint32_t count;
    memcpy(&count, p + 8, 4);
    if (count > maxEntries) return bad();
    NSUInteger pos = 12;
    bool corrupt = false;
    for (uint32_t i = 0; i < count; ++i) {
        @autoreleasepool {
            if (file.length - pos < 36) { corrupt = true; break; }
            NmAirCacheKey key{};
            memcpy(key.bytes, p + pos, 32);
            NSData *k = [NSData dataWithBytes:key.bytes length:32];
            uint32_t len;
            memcpy(&len, p + pos + 32, 4);
            pos += 36;
            if (len < 128 || len > file.length - pos || archive->_gkEntries[k]) { corrupt = true; break; }
            NSData *blob = [NSData dataWithBytes:p + pos length:len];
            NmAirCompiledShader shader{};
            if (!decode(blob, key, &shader)) { corrupt = true; break; }
            nm_air_shader_free(&shader);
            archive->_gkEntries[k] = blob;
            pos += len;
        }
    }
    if (corrupt || pos != file.length) return bad();
    return YES;
}

static BOOL save(NMV2BinaryArchive *archive, NSURL *url, NSError **error) {
    if (!url.isFileURL) return fail(error, @"Expected file URL");
    NSDictionary<NSData *, NSData *> *entries;
    { os_unfair_lock_lock(&gGkBinaryArchiveLock); entries = [archive->_gkEntries copy]; os_unfair_lock_unlock(&gGkBinaryArchiveLock); }
    if (entries.count > maxEntries) return fail(error, @"Too many A690 functions");
    NSMutableData *file = [NSMutableData dataWithBytes:magic length:8];
    uint32_t count = (uint32_t)entries.count;
    [file appendBytes:&count length:4];
    for (NSData *key in entries) {
        NSData *data = entries[key];
        if (file.length + 36 + data.length > limit) return fail(error, @"Archive exceeds 256 MiB");
        uint32_t length = (uint32_t)data.length;
        [file appendData:key];
        [file appendBytes:&length length:4];
        [file appendData:data];
    }
    return [file writeToURL:url options:NSDataWritingAtomic error:error];
}
} // namespace gkarchive
