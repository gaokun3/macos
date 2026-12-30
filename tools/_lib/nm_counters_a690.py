"""Wire Metal counters to the existing token-aware WriteTimestamp command."""

from pathlib import Path


def stage(mm):
    def sub(old, new):
        nonlocal mm
        if mm.count(old) != 1:
            raise ValueError(f"counter anchor changed: {old[:80]}")
        mm = mm.replace(old, new)

    inc = Path(__file__).resolve().parents[2] / "gpu/native/GaokunCounters.inc"
    sub("@implementation NMV2CommandBuffer\n", inc.read_text(encoding="utf8") +
        "\n@implementation NMV2CommandBuffer\n")
    sub("""- (BOOL)supportsCounterSampling:(MTLCounterSamplingPoint)samplingPoint {
    (void)samplingPoint;
    return NO;
}""", """- (BOOL)supportsCounterSampling:(MTLCounterSamplingPoint)point {
    return point == MTLCounterSamplingPointAtDrawBoundary ||
           point == MTLCounterSamplingPointAtDispatchBoundary ||
           point == MTLCounterSamplingPointAtBlitBoundary;
}
- (NSArray<id<MTLCounterSet>> *)counterSets {
    static NSArray *sets;
    static dispatch_once_t once;
    dispatch_once(&once, ^{ sets = @[[GKTimestampSet new]]; });
    return sets;
}
- (id<MTLCounterSampleBuffer>)newCounterSampleBufferWithDescriptor:
        (MTLCounterSampleBufferDescriptor *)desc error:(NSError **)error {
    if (![desc.counterSet isKindOfClass:[GKTimestampSet class]] ||
        desc.storageMode != MTLStorageModeShared || !desc.sampleCount ||
        desc.sampleCount > NSUIntegerMax / 8) {
        if (error) *error = nm_make_error(NM_V2_ERR_INVALID_ARG, @"Expected shared A690 timestamps");
        return nil;
    }
    GKCounterBuffer *buf = [GKCounterBuffer new];
    buf.device = (id<MTLDevice>)self;
    buf.label = desc.label;
    buf.sampleCount = desc.sampleCount;
    buf->_ticks = (NMV2Buffer *)[buf.device newBufferWithLength:desc.sampleCount * 8
                                                        options:MTLResourceStorageModeShared];
    void *data = [buf->_ticks contents];
    if (!data) {
        if (error) *error = nm_make_error(NM_V2_ERR_BACKEND, @"Timestamp allocation failed");
        return nil;
    }
    memset(data, 0xff, desc.sampleCount * 8);
    return buf;
}""")
    for kind in ("Blit", "Compute", "Render"):
        name = f"NMV2{kind}CommandEncoder"
        decl = f"@interface {name} : NMV2Object <MTL{kind}CommandEncoder> {{\n@public\n"
        sub(decl, decl + "    NSArray *_gkEndSamples;\n")
        start = "@implementation " + name + "\n"
        flush = "    if (_pendingIndexedDrawCount) (void)[self _flushPendingIndexedDraws];\n" if kind == "Render" else ""
        sub(start, start + """- (void)sampleCountersInBuffer:(id<MTLCounterSampleBuffer>)buffer
                 atSampleIndex:(NSUInteger)index withBarrier:(BOOL)barrier {
    (void)barrier; // The A690 emitter always takes the stronger, ordered sample.
""" + flush + """    gkSample(_cmdBuf, buffer, index);
}
""")
        i = mm.index("- (void)endEncoding {", mm.index(start))
        if kind == "Render":
            i = mm.index("    const uint32_t pendingCopyCount", i)
        else:
            i = mm.index("{", i) + 1
        mm = mm[:i] + """
    if (_gkEndSamples) {
        gkEndSamples(_cmdBuf, _gkEndSamples);
        _gkEndSamples = nil;
    }
""" + mm[i:]
    for kind, call in (("Blit", "blitCommandEncoder"), ("Compute", "computeCommandEncoderWithDispatchType:dt")):
        i = mm.index(f")%sCommandEncoderWithDescriptor:" % kind.lower())
        j = mm.index(f"    return [self {call}];", i)
        mm = mm[:j] + f"""    auto *encoder = (NMV2{kind}CommandEncoder *)[self {call}];
    if (encoder) encoder->_gkEndSamples = gkBeginSamples(self, descriptor);
    return encoder;""" + mm[mm.index("\n}", j):]
    begin = "    const int32_t rc = (hasVisDesc || hasSepStencil)"
    sub(begin, "    NSArray *gkEnds = gkBeginSamples(self, desc);\n" + begin)
    sub("    enc->_ended = NO;", "    enc->_gkEndSamples = gkEnds;\n    enc->_ended = NO;")
    return mm
