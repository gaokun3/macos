// SPDX-License-Identifier: BSD-2-Clause-Patent
// Only expose the free-running, non-multiplexed A690 counter.
@interface GKTimestamp : NSObject <MTLCounter>
@end
@implementation GKTimestamp
- (NSString *)name { return MTLCommonCounterTimestamp; }
@end
@interface GKTimestampSet : NSObject <MTLCounterSet>
@end
@implementation GKTimestampSet
- (NSString *)name { return MTLCommonCounterSetTimestamp; }
- (NSArray<id<MTLCounter>> *)counters { return @[[GKTimestamp new]]; }
@end

@interface GKCounterBuffer : NSObject <MTLCounterSampleBuffer> {
@public
    NMV2Buffer *_ticks;
}
@property(nonatomic, strong) id<MTLDevice> device;
@property(nonatomic, copy) NSString *label;
@property(nonatomic) NSUInteger sampleCount;
@end

@implementation GKCounterBuffer
- (NSData *)resolveCounterRange:(NSRange)range {
    if (range.location > _sampleCount || range.length > _sampleCount - range.location) return nil;
    const auto *raw = (const uint64_t *)[_ticks contents];
    if (!raw) return nil;
    NSMutableData *result = [NSMutableData dataWithLength:range.length * sizeof(MTLCounterResultTimestamp)];
    auto *out = (MTLCounterResultTimestamp *)result.mutableBytes;
    for (NSUInteger i = 0; i < range.length; ++i) {
        uint64_t ticks = raw[range.location + i];
        // 10^9 / 19,200,000 = 625 / 12. Avoid overflow after extended uptime.
        __uint128_t ns = (__uint128_t)ticks * 625 / 12;
        out[i].timestamp = ns >= UINT64_MAX ? MTLCounterErrorValue : (uint64_t)ns;
    }
    return result;
}
@end

static void gkSample(NMV2CommandBuffer *cb, id<MTLCounterSampleBuffer> sample, NSUInteger index) {
    if (!cb || !cb->_batch || index == MTLCounterDontSample) return;
    if (![sample isKindOfClass:[GKCounterBuffer class]] || sample.device != cb->_device ||
        index >= sample.sampleCount) {
        NMV2_LOCK(cb) { cb->_error = nm_make_error(NM_V2_ERR_INVALID_ARG, @"Invalid A690 sample or index"); }
        return;
    }
    NMV2Buffer *b = ((GKCounterBuffer *)sample)->_ticks;
    std::vector<NMV2CmdPhysAccess> accesses;
    nm_v2_append_buffer_subrange_access(accesses, b, index * 8, 8, YES);
    if (![cb _recordCommandAccesses:accesses allowSplit:!cb->_inRenderPass outDidSplit:nullptr]) return;
    [cb->_retainedObjects addObject:b];
    [cb->_retainedObjects addObject:sample];
    const auto &r = b->_res;
    int32_t rc = nm_v2_batch_write_timestamp(cb->_batch, r.token_id, r.token_generation,
                                             r.token_kind, r.token_flags, index * 8);
    if (rc != NM_V2_OK) {
        NMV2_LOCK(cb) { cb->_error = nm_make_error(rc, @"A690 timestamp encode failed"); }
    } else cb->_hasGpuCommands = YES;
}

// Snapshot the requested end indices at encoder creation. Never read a mutable
// pass descriptor from endEncoding. Vertex and fragment processing can overlap
// on A690, so render attachments bound both stages with the enclosing pass.
static NSArray *gkBeginSamples(NMV2CommandBuffer *cb, id pass) {
    if (!pass) return nil;
    NSMutableArray *ends = nil;
    auto pair = [&](id<MTLCounterSampleBuffer> buf, NSUInteger start, NSUInteger end) {
        if (!buf) return;
        gkSample(cb, buf, start);
        if (end != MTLCounterDontSample) {
            if (!ends) ends = [NSMutableArray array];
            [ends addObject:@[buf, @(end)]];
        }
    };
    for (NSUInteger i = 0; i < 4; ++i) {
        if ([pass isKindOfClass:[MTLRenderPassDescriptor class]]) {
            auto *a = ((MTLRenderPassDescriptor *)pass).sampleBufferAttachments[i];
            pair(a.sampleBuffer, a.startOfVertexSampleIndex, a.endOfVertexSampleIndex);
            pair(a.sampleBuffer, a.startOfFragmentSampleIndex, a.endOfFragmentSampleIndex);
        } else if ([pass isKindOfClass:[MTLComputePassDescriptor class]]) {
            auto *a = ((MTLComputePassDescriptor *)pass).sampleBufferAttachments[i];
            pair(a.sampleBuffer, a.startOfEncoderSampleIndex, a.endOfEncoderSampleIndex);
        } else if ([pass isKindOfClass:[MTLBlitPassDescriptor class]]) {
            auto *a = ((MTLBlitPassDescriptor *)pass).sampleBufferAttachments[i];
            pair(a.sampleBuffer, a.startOfEncoderSampleIndex, a.endOfEncoderSampleIndex);
        }
    }
    return ends;
}
static void gkEndSamples(NMV2CommandBuffer *cb, NSArray *ends) {
    for (NSArray *pair in ends) gkSample(cb, pair[0], [pair[1] unsignedIntegerValue]);
}
