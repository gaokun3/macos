// SPDX-License-Identifier: BSD-2-Clause-Patent
// NM14 — A690 host-offline canary orchestration for a future KMD adapter.
// Pure freestanding C++17, no libc++, allocator, RTTI, exceptions or I/O.
// A callback completion is NOT a hardware observation. All readback values
// are inspected as caller-provided memory after that callback returns; the
// host tests synthesize both success and failure bytes. No GPU access here.
#ifndef GAOKUN_A690_CANARY_RUNNER_H
#define GAOKUN_A690_CANARY_RUNNER_H
#include "GaokunA690Canary.h"
#include "GaokunA690GraphicsCanary.h"
namespace gaokun::a690::runner {
namespace cc=gaokun::a690::canary;
namespace gc=gaokun::a690::gfxcanary;
namespace arena=gaokun::a690::arena;
namespace admission=gaokun::a690::admission;
namespace batch=gaokun::a690::batch;
using GraphicsCanaryRestoreMode=gc::GraphicsCanaryRestoreMode;

// One fixed gaokun_session row: char row[96]. Formatter output is NUL-terminated
// and at most 95 text bytes (valid-result worst case is measured by NM14 tests).
inline constexpr size_t kA690CanaryRunnerLogBytes=96U;
inline constexpr uint32_t kA690CanaryNoErrorOffset=UINT32_MAX;

// The callback is synchronous from the runner's viewpoint: submit the raw IB1
// at ibIova/ibDwords to the caller's owned ring (adding only the caller's normal
// CP_INDIRECT_BUFFER wrapper/fence as required by that ring), wait boundedly for
// its ring completion and make completed GPU writes visible to CPU before return.
// *fenceSeq is initialised to zero on entry; the adapter may publish the actual
// nonzero ring sequence. Return 0 only after completion is observed. Return
// kA690CanarySubmitTimedOut when completion is not observed within the bound.
// Any other nonzero return is a submit failure. The runner never schedules or
// waits by itself and never retries an uncertain submission. Context is caller-
// owned (for example a KMD ring/session pointer) and is passed through unchanged.
using A690CanarySubmitIb1 = int (*)(void *context,uint64_t ibIova,uint32_t ibDwords,uint32_t *fenceSeq);
inline constexpr int kA690CanarySubmitOk=0;
inline constexpr int kA690CanarySubmitTimedOut=1;

// Caller-owned CPU-only scratch, large enough for both NM13 builders. It is
// never a GPU BO, never part of ABI/wire, and must not be shared by concurrent
// calls. Keep it outside stack frames (the three members total >120 KiB).
struct A690CanaryRunnerWorkspace {
    admission::A690AdmissionScratch admission{};
    cc::A690CanaryPackage computePackage{};
    gc::A690GraphicsCanaryPackage graphicsPackage{};
};

// A single runner call performs two separate, fail-fast lifecycle phases on the
// same caller-owned split window: compute NM0 first, then graphics NM1. Each
// phase rebuilds/zeroes its own canonical prefix, submits once, and reads back
// only after that callback reports completion. Compute readback therefore runs
// before graphics is allowed to overwrite the shared RW memory. If compute is
// not Ok, graphics is NOT submitted and nm1 remains NotRun. There is no retry.
//
// roCpu/roSize and rwCpu/rwSize describe two distinct, 4-byte-aligned CPU BO
// images inside the caller's existing BO objects. The canonical prefix is
// RO [roIova,roIova+12288), RW [rwIova,rwIova+24576) and must be one contiguous
// GPU IOVA window: rwIova == roIova + 12288. Extra capacity is allowed but is
// never read, written, zeroed or treated as canary content by this runner.
// Builders receive exactly the canonical capacities, so caller extra capacity
// need not have a particular page alignment and cannot affect Arena capacity.
// The caller supplies and maps the BO pair, allocates SMMU permissions (RO:
// read only; RW: read/write), allocates ring sequence numbers and maintains all
// caches/barriers/ownership. A prior GPU user must be quiescent before build.

// Stable overall and per-canary numeric result codes (log prints decimals; NotRun
// is 255). Zero means success; nonzero is never an instruction to retry.
enum class A690CanaryRunnerStatus:uint32_t { Ok=0,InvalidArgument=1,ComputeFailed=2,GraphicsFailed=3 };
enum class A690CanaryNm0Code:uint32_t {
    Ok=0,BuildRejected=1,SubmitFailed=2,FenceTimedOut=3,FenceMismatch=4,
    SsboMismatch=5,NonZeroTail=6,ReadbackRejected=7,NotRun=255U
};
enum class A690CanaryNm1Code:uint32_t {
    Ok=0,BuildRejected=1,SubmitFailed=2,FenceTimedOut=3,FenceMismatch=4,
    ChannelSwapDetected=5,PixelMismatch=6,ReadbackRejected=7,NotRun=255U
};

// Sensor flag derived only from synthesized/read-back pixel words: 0 none of
// the 4096 pixels equals the B/R-swapped byte oracle; 1 all 4096 do (NM13
// ChannelSwapDetected when fence is good); 2 some but not all do (NM13 remains
// PixelMismatch); NotTested means graphics readback was never reached.
enum class A690CanaryChannelSwap:uint8_t { NotTested=0,None=1,Partial=2,Full=3 };

struct A690CanaryRunnerRequest {
    uint8_t *roCpu=nullptr; uint64_t roIova=0ULL; size_t roSize=0U;
    uint8_t *rwCpu=nullptr; uint64_t rwIova=0ULL; size_t rwSize=0U;
    A690CanarySubmitIb1 submitIb1=nullptr; void *submitContext=nullptr;
    GraphicsCanaryRestoreMode restoreMode=GraphicsCanaryRestoreMode::Union25;
    A690CanaryRunnerWorkspace *workspace=nullptr;
};

// Values are caller-visible diagnostics. First-error offsets are relative to
// rwCpu: compute fence 0x1000, first bad SSBO word index*4, first nonzero tail
// byte; graphics fence 0x4000, first nonmatching pixel (y*256+x*4). Success
// uses zero. No-errorOffset means there is no memory offset for this failure
// (configuration, build or generic submit callback failure). A timeout does
// not read potentially in-flight memory: its fenceValue is zero and its offset
// is the expected fence byte offset. Readback reports are meaningful only when
// that stage reached readback; they always retain the NM13 full diagnostics.
// restoreMode is the requested mode. Raw build errors and callback return codes
// remain available for a KMD log, but are not embedded in the short row.
struct A690CanaryRunnerResult {
    A690CanaryRunnerStatus status=A690CanaryRunnerStatus::InvalidArgument;
    A690CanaryNm0Code nm0=A690CanaryNm0Code::NotRun;
    A690CanaryNm1Code nm1=A690CanaryNm1Code::NotRun;
    uint32_t computeFenceValue=0U,graphicsFenceValue=0U;
    uint32_t computeFirstErrorOffset=kA690CanaryNoErrorOffset;
    uint32_t graphicsFirstErrorOffset=kA690CanaryNoErrorOffset;
    GraphicsCanaryRestoreMode restoreMode=GraphicsCanaryRestoreMode::Union25;
    A690CanaryChannelSwap channelSwap=A690CanaryChannelSwap::NotTested;
    int32_t submitReturnCode[2]={0,0};
    uint32_t fenceSeq[2]={0U,0U};
    uint32_t ibDwords[2]={0U,0U};
    uint64_t ibIova=0ULL;
    cc::A690CanaryError computeBuildError=cc::A690CanaryError::Ok;
    gc::A690GraphicsCanaryError graphicsBuildError=gc::A690GraphicsCanaryError::Ok;
    cc::A690CanaryReadbackReport computeReadback{};
    gc::A690GraphicsCanaryReadbackReport graphicsReadback{};
};

inline uint32_t a690RunnerPixelOffset(const gc::A690GraphicsCanaryReadbackReport &r){
    return r.firstMismatchY*gc::kRenderTargetRowBytes+r.firstMismatchX*4U;
}

// One zero-dependency entry, no memory allocation and no callbacks on rejected
// configuration. Returns out->status. out is completely reset before use; a
// null out has no writable result and returns InvalidArgument.
__attribute__((noinline)) inline A690CanaryRunnerStatus runA690CanaryRunner(const A690CanaryRunnerRequest &request,A690CanaryRunnerResult *out){
    if(out==nullptr)return A690CanaryRunnerStatus::InvalidArgument;
    *out=A690CanaryRunnerResult{};
    out->restoreMode=request.restoreMode;
    const bool modeOk=request.restoreMode==GraphicsCanaryRestoreMode::Union25||request.restoreMode==GraphicsCanaryRestoreMode::Graphics21;
    constexpr uint64_t kRoBytes=uint64_t(cc::kCanaryRoPrefixBytes);
    const bool geometryOk=request.roIova!=0ULL&&(request.roIova&(uint64_t(gc::kOsPageBytes)-1ULL))==0ULL&&
        request.roIova<=batch::kBatchIovaLimit-uint64_t(gc::kGraphicsCanaryGpuWindowBytes)&&
        request.rwIova==request.roIova+kRoBytes;
    const bool backingOk=request.roCpu!=nullptr&&request.rwCpu!=nullptr&&
        request.roSize>=size_t(cc::kCanaryRoPrefixBytes)&&request.rwSize>=size_t(gc::kRwSuffixBytes)&&
        (reinterpret_cast<uintptr_t>(request.roCpu)&3U)==0U&&(reinterpret_cast<uintptr_t>(request.rwCpu)&3U)==0U&&
        !arena::arenaByteRangesOverlap(request.roCpu,request.roSize,request.rwCpu,request.rwSize);
    if(!modeOk||!geometryOk||!backingOk||request.submitIb1==nullptr||request.workspace==nullptr)return out->status;
    admission::A690AdmissionScratch &scratch=request.workspace->admission;
    cc::A690CanaryPackage &compute=request.workspace->computePackage;
    gc::A690GraphicsCanaryPackage &graphics=request.workspace->graphicsPackage;
    out->status=A690CanaryRunnerStatus::ComputeFailed;
    out->ibIova=request.roIova;

    // NM0: build directly into the two BO CPU mappings, submit exactly once,
    // then inspect compute RW at its fence and SSBO/tail offsets.
    const cc::A690CanaryError ce=cc::buildA690ComputeCanaryPackageSplit(request.roIova,&scratch,request.roCpu,size_t(cc::kCanaryRoPrefixBytes),request.rwCpu,size_t(cc::kCanaryRwSuffixBytes),&compute);
    if(ce!=cc::A690CanaryError::Ok){out->computeBuildError=ce;out->nm0=A690CanaryNm0Code::BuildRejected;return out->status;}
    out->ibDwords[0]=compute.ibDwords;
    uint32_t seq=0U;
    const int submit0=request.submitIb1(request.submitContext,request.roIova,compute.ibDwords,&seq);
    out->submitReturnCode[0]=submit0;out->fenceSeq[0]=seq;
    if(submit0!=kA690CanarySubmitOk){
        out->nm0=submit0==kA690CanarySubmitTimedOut?A690CanaryNm0Code::FenceTimedOut:A690CanaryNm0Code::SubmitFailed;
        if(submit0==kA690CanarySubmitTimedOut)out->computeFirstErrorOffset=uint32_t(cc::kCanaryReadbackFenceOffset);
        return out->status;
    }
    const cc::A690CanaryError cr=cc::verifyA690ComputeCanaryReadback(request.rwCpu,request.rwSize,&out->computeReadback);
    out->computeFenceValue=out->computeReadback.fenceValue;out->computeFirstErrorOffset=0U;
    switch(cr){
    case cc::A690CanaryError::Ok: out->nm0=A690CanaryNm0Code::Ok;break;
    case cc::A690CanaryError::FenceMismatch: out->nm0=A690CanaryNm0Code::FenceMismatch;out->computeFirstErrorOffset=uint32_t(cc::kCanaryReadbackFenceOffset);break;
    case cc::A690CanaryError::SsboMismatch: out->nm0=A690CanaryNm0Code::SsboMismatch;out->computeFirstErrorOffset=out->computeReadback.firstBadSsboWord*4U;break;
    case cc::A690CanaryError::NonZeroTail: out->nm0=A690CanaryNm0Code::NonZeroTail;out->computeFirstErrorOffset=out->computeReadback.firstNonZeroOffset;break;
    default: out->nm0=A690CanaryNm0Code::ReadbackRejected;out->computeFirstErrorOffset=kA690CanaryNoErrorOffset;break;
    }
    if(out->nm0!=A690CanaryNm0Code::Ok)return out->status;

    // NM1: graphics builder overwrites the canonical RO/RW prefix only after a
    // successful NM0 readback. Mode is explicit and preserved in the result.
    out->status=A690CanaryRunnerStatus::GraphicsFailed;
    const gc::A690GraphicsCanaryError gbe=gc::buildA690GraphicsCanaryPackageSplitWithRestore(request.roIova,&scratch,request.roCpu,size_t(gc::kRoPrefixBytes),request.rwCpu,size_t(gc::kRwSuffixBytes),request.restoreMode,&graphics);
    if(gbe!=gc::A690GraphicsCanaryError::Ok){out->graphicsBuildError=gbe;out->nm1=A690CanaryNm1Code::BuildRejected;return out->status;}
    out->ibDwords[1]=graphics.ibDwords;
    seq=0U;
    const int submit1=request.submitIb1(request.submitContext,request.roIova,graphics.ibDwords,&seq);
    out->submitReturnCode[1]=submit1;out->fenceSeq[1]=seq;
    if(submit1!=kA690CanarySubmitOk){
        out->nm1=submit1==kA690CanarySubmitTimedOut?A690CanaryNm1Code::FenceTimedOut:A690CanaryNm1Code::SubmitFailed;
        if(submit1==kA690CanarySubmitTimedOut)out->graphicsFirstErrorOffset=uint32_t(gc::kGraphicsCanaryRwFenceOffset);
        return out->status;
    }
    const gc::A690GraphicsCanaryError gr=gc::verifyA690GraphicsCanaryReadback(request.rwCpu,request.rwSize,&out->graphicsReadback);
    out->graphicsFenceValue=out->graphicsReadback.fenceValue;out->graphicsFirstErrorOffset=0U;
    if(gr==gc::A690GraphicsCanaryError::Ok||gr==gc::A690GraphicsCanaryError::FenceMismatch||
       gr==gc::A690GraphicsCanaryError::ChannelSwapDetected||gr==gc::A690GraphicsCanaryError::PixelMismatch){
        const uint32_t swapped=out->graphicsReadback.channelSwappedPixels;
        out->channelSwap=swapped==0U?A690CanaryChannelSwap::None:
            (swapped==gc::kRenderTargetWidth*gc::kRenderTargetHeight?A690CanaryChannelSwap::Full:A690CanaryChannelSwap::Partial);
    }
    switch(gr){
    case gc::A690GraphicsCanaryError::Ok: out->nm1=A690CanaryNm1Code::Ok;out->status=A690CanaryRunnerStatus::Ok;break;
    case gc::A690GraphicsCanaryError::FenceMismatch: out->nm1=A690CanaryNm1Code::FenceMismatch;out->graphicsFirstErrorOffset=uint32_t(gc::kGraphicsCanaryRwFenceOffset);break;
    case gc::A690GraphicsCanaryError::ChannelSwapDetected: out->nm1=A690CanaryNm1Code::ChannelSwapDetected;out->graphicsFirstErrorOffset=a690RunnerPixelOffset(out->graphicsReadback);break;
    case gc::A690GraphicsCanaryError::PixelMismatch: out->nm1=A690CanaryNm1Code::PixelMismatch;out->graphicsFirstErrorOffset=a690RunnerPixelOffset(out->graphicsReadback);break;
    default: out->nm1=A690CanaryNm1Code::ReadbackRejected;out->graphicsFirstErrorOffset=kA690CanaryNoErrorOffset;break;
    }
    return out->status;
}

namespace runnerLogDetail {
inline size_t text(char *dst,size_t at,const char *s){while(*s!=0&&at<kA690CanaryRunnerLogBytes-1U)dst[at++]=*s++;return at;}
inline size_t ch(char *dst,size_t at,char c){if(at<kA690CanaryRunnerLogBytes-1U)dst[at++]=c;return at;}
inline size_t dec(char *dst,size_t at,uint32_t v){char b[10];size_t n=0U;do{b[n++]=char('0'+v%10U);v/=10U;}while(v!=0U);if(n>kA690CanaryRunnerLogBytes-1U-at)n=kA690CanaryRunnerLogBytes-1U-at;for(size_t i=0;i<n;++i)dst[at+i]=b[n-1U-i];return at+n;}
inline size_t hex8(char *dst,size_t at,uint32_t v){static const char h[]="0123456789ABCDEF";for(int shift=28;shift>=0;shift-=4)at=ch(dst,at,h[(v>>uint32_t(shift))&15U]);return at;}
inline size_t offset(char *dst,size_t at,uint32_t v){return hex8(dst,text(dst,at,"0x"),v);}
inline char swapMark(A690CanaryChannelSwap s){switch(s){case A690CanaryChannelSwap::None:return '0';case A690CanaryChannelSwap::Full:return '1';case A690CanaryChannelSwap::Partial:return '2';default:return '-';}}
}
// Always NUL-terminates when line!=nullptr/cap>0, never writes past cap-1 and
// returns the full length as if capacity were 96 (the fixed row budget). For
// valid runner results the full text is shorter than 96 and never truncates.
// Log grammar (decimal codes, 8-digit hex fence/offset, no newline):
// NM14 rc=<status> NM0=<code> NM1=<code> f0=<fence>@<offset> f1=<fence>@<offset> m=<mode> s=<flag>
// s: - not measured, 0 no swapped words, 1 all 4096 swapped, 2 partial swap.
__attribute__((noinline)) inline size_t formatA690CanaryRunnerLog(const A690CanaryRunnerResult &r,char *line,size_t cap){
    char dst[kA690CanaryRunnerLogBytes];
    size_t at=0U;
    at=runnerLogDetail::text(dst,at,"NM14 rc=");at=runnerLogDetail::dec(dst,at,uint32_t(r.status));
    at=runnerLogDetail::text(dst,at," NM0=");at=runnerLogDetail::dec(dst,at,uint32_t(r.nm0));
    at=runnerLogDetail::text(dst,at," NM1=");at=runnerLogDetail::dec(dst,at,uint32_t(r.nm1));
    at=runnerLogDetail::text(dst,at," f0=");at=runnerLogDetail::hex8(dst,at,r.computeFenceValue);at=runnerLogDetail::ch(dst,at,'@');at=runnerLogDetail::offset(dst,at,r.computeFirstErrorOffset);
    at=runnerLogDetail::text(dst,at," f1=");at=runnerLogDetail::hex8(dst,at,r.graphicsFenceValue);at=runnerLogDetail::ch(dst,at,'@');at=runnerLogDetail::offset(dst,at,r.graphicsFirstErrorOffset);
    const char *mode=r.restoreMode==GraphicsCanaryRestoreMode::Union25?"Union25":r.restoreMode==GraphicsCanaryRestoreMode::Graphics21?"Graphics21":"Invalid";
    at=runnerLogDetail::text(dst,at," m=");at=runnerLogDetail::text(dst,at,mode);
    at=runnerLogDetail::text(dst,at," s=");at=runnerLogDetail::ch(dst,at,runnerLogDetail::swapMark(r.channelSwap));
    dst[at]=0;
    if(line!=nullptr&&cap!=0U){const size_t n=at<cap-1U?at:cap-1U;for(size_t i=0;i<n;++i)line[i]=dst[i];line[n]=0;}
    return at;
}
} // namespace gaokun::a690::runner
#endif
