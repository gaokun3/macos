"""Expose the pinned AIR cache codec in memory and bind it to Metal archives."""

from pathlib import Path


def once(text, old, new):
    if text.count(old) != 1:
        raise ValueError(f"archive anchor changed: {old[:80]}")
    return text.replace(old, new)


def codec(text):
    start = text.index("NmAirCacheStatus nm_air_cache_store_ex(")
    body = text.index("    if (!cache_dir", start)
    end = text.index("    const bool metal_sandbox =", body)
    encode = once(text[body:end], "!cache_dir || !cache_dir[0] || ", "")
    encode = once(encode, "    std::vector<uint8_t> file_buf;\n", "")
    text = (text[:start] + """NmAirCacheStatus gk_air_encode(const NmAirCacheKey *key,
        const NmAirCompiledShader *shader, std::vector<uint8_t> &file_buf) {
""" + encode + """    return NM_AIR_CACHE_STORED;
}

""" + text[start:body] + """    if (!cache_dir || !cache_dir[0]) return NM_AIR_CACHE_ERR_INVALID;
    std::vector<uint8_t> file_buf;
    const auto encoded = gk_air_encode(key, shader, file_buf);
    if (encoded != NM_AIR_CACHE_STORED) return encoded;
""" + text[end:])
    return once(text, "static NmAirCacheStatus decode_cache_blob(", "NmAirCacheStatus gk_air_decode(").replace(
        "decode_cache_blob(", "gk_air_decode(")


def stage(mm, air_cpp):
    path = air_cpp / "air_cache.cpp"
    path.write_text(codec(path.read_text(encoding="utf-8")), encoding="utf-8")
    native = Path(__file__).resolve().parents[2] / "gpu/native"
    anchor = "@interface NMV2BinaryArchive : NMV2Object <MTLBinaryArchive> {\n@public\n"
    mm = once(mm, anchor, anchor + "    NSMutableDictionary<NSData *, NSData *> *_gkEntries;\n")
    pos = mm.index("@end", mm.index(anchor)) + 4
    mm = mm[:pos] + "\n" + (native / "GaokunBinaryArchive.inc").read_text(encoding="utf-8") + mm[pos:]
    mm = once(mm, "supportsBinaryArchives { return NO;", "supportsBinaryArchives { return YES;")
    start = mm.index("@implementation NMV2BinaryArchive")
    for method, impl in (
        ("addComputePipelineFunctions", "gkarchive::add(self, descriptor, false, error)"),
        ("addRenderPipelineFunctions", "gkarchive::add(self, descriptor, true, error)"),
        ("serializeToURL", "gkarchive::save(self, url, error)"),
    ):
        i = mm.index(" {", mm.index("- (BOOL)" + method, start)) + 2
        mm = mm[:i] + "\n    return " + impl + ";" + mm[mm.index("\n}", i):]
    i = mm.index(" {", mm.index("- (id<MTLBinaryArchive>)newBinaryArchiveWithDescriptor:")) + 2
    mm = mm[:i] + """
    if (!descriptor) {
        gkarchive::fail(error, @"Missing binary archive descriptor");
        return nil;
    }
    NMV2BinaryArchive *archive = [[NMV2BinaryArchive alloc] init];
    archive->_device = (id<MTLDevice>)self;
    if (!gkarchive::load(archive, descriptor.url, error)) return nil;
    return archive;""" + mm[mm.index("\n}", i):]

    # Use private function copies even for warm unspecialized functions. Never
    # overwrite a shared function's immutable reflection during archive capture.
    for old, new in (
        ("hasAirSource && (hasLocalOverride ||", "hasAirSource && (gkArchiveActive || hasLocalOverride ||"),
        ("if (vsResolvedLinked.count > 0 && vsMissingLinked == 0 && vsHasAirSource)",
         "if (vsHasAirSource && (gkArchiveActive || (vsResolvedLinked.count > 0 && vsMissingLinked == 0)))"),
        ("|| needSampleClone) && fsHasAirSource", "|| needSampleClone || gkArchiveActive) && fsHasAirSource"),
    ):
        mm = once(mm, old, new)
    anchor = "    const BOOL needsCloneCompile ="
    mm = once(mm, anchor, "    const bool gkArchiveActive = gkarchive::current && gkarchive::current->active();\n" + anchor)
    # The options overload calls the ordinary render entry point. Propagate
    # strict mode and the add transaction across this nested call.
    for method, token, opts in (
        ("Compute", "MTLAutoreleasedComputePipelineReflection", "options"),
        ("Render", "MTLAutoreleasedRenderPipelineReflection", "options"),
        ("Render", None, "MTLPipelineOptionNone"),
    ):
        i = mm.index(f"- (id<MTL{method}PipelineState>)new{method}PipelineStateWithDescriptor:")
        if token:
            i = mm.index(token, i)
        i = mm.index(" {", i) + 2
        code = """
    auto *outer = gkarchive::current;
    gkarchive::Build build(descriptor.binaryArchives,
        (outer && outer->strict) ? MTLPipelineOptionFailOnBinaryArchiveMiss : """ + opts + """,
        outer ? outer->pending : nil);
"""
        if token is None:
            code += "    const bool gkArchiveActive = build.active();\n"
        mm = mm[:i] + code + mm[i:]
    mm = once(mm, "if (!captureDebug && (cacheDir || sysCacheDir || seedPack || seedDir))",
              """auto *archive = gkarchive::current;
        if (!captureDebug && (cacheDir || sysCacheDir || seedPack || seedDir || archive))""")
    mm = once(mm, "        if (haveKey && cacheDir) {", """        if (archive && archive->active()) {
            if (haveKey && archive->lookup(cacheKey, &compiled)) {
                cacheHit = true;
                ast = NM_AIR_OK;
            } else if (archive->strict) {
                return gkarchive::fail(error, @"A690 binary archive miss");
            }
        }
        if (!cacheHit && haveKey && cacheDir) {""")
    anchor = '#else\n        const char *cacheOnlyEnv = getenv("NATIVE_METAL_AIR_CACHE_ONLY");'
    return once(mm, anchor, """        if (archive && archive->pending && ast == NM_AIR_OK) {
            if (haveKey) archive->capture(cacheKey, &compiled);
            else archive->failed = true;
        }
""" + anchor)
