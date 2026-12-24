// Gaokun A690 NM9 — bounded-stack wire admission wrapper. Host-offline only.
#ifndef GAOKUN_A690_ADMISSION_H
#define GAOKUN_A690_ADMISSION_H
#include "GaokunA690WireBridge.h"
namespace gaokun::a690::admission {
using namespace gaokun::a690::wire;
using gaokun::a690::TargetError;
enum class A690AdmissionError:uint32_t { Ok=0,InvalidArgument,WireRejected,TargetRejected,BufferTooSmall };
inline const char *admissionErrorName(A690AdmissionError e){switch(e){case A690AdmissionError::Ok:return "Ok";case A690AdmissionError::InvalidArgument:return "InvalidArgument";case A690AdmissionError::WireRejected:return "WireRejected";case A690AdmissionError::TargetRejected:return "TargetRejected";case A690AdmissionError::BufferTooSmall:return "BufferTooSmall";}return "UnknownAdmissionError";}
// The only potentially large object is caller-owned.  No value of this type
// is constructed inside the admission call chain.
struct A690AdmissionScratch { A690WirePlan plan{}; };
struct A690AdmissionSummary {
    uint64_t pm4Fnv1a64=0ULL;
    uint32_t pm4Dwords=0U,opCount=0U,computeOps=0U,solidOps=0U,quadOps=0U;
    uint32_t type4Packets=0U,type7Packets=0U,wireError=0U,targetError=0U;
};

// Decode into scratch->plan with NM8 validation, then emit with NM7's bounded
// core.  On every failure *outSummary is zero, *outDwords is zero and the PM4
// buffer is untouched.  The legacy emitA690WireBatchPm4(bytes,...,outDigest)
// remains source-compatible for NM8 but is intentionally host-only.
inline A690AdmissionError admitA690WireBatch(const uint8_t *bytes,size_t len,const A690WireRegistry &registry,const A690WireBridgeContext &ctx,A690AdmissionScratch *scratch,uint32_t *outPm4,size_t outCap,size_t *outDwords,A690AdmissionSummary *outSummary){
    if(outSummary!=nullptr)__builtin_memset(outSummary,0,sizeof(*outSummary));
    if(outDwords!=nullptr)*outDwords=0U;
    if(scratch==nullptr||outPm4==nullptr||outDwords==nullptr||outSummary==nullptr)return A690AdmissionError::InvalidArgument;
    A690WirePlan &plan=scratch->plan;
    WireError we=lowerA690WireBatchInto(bytes,len,registry,ctx,plan);
    if(we!=WireError::Ok){wireResetPlan(plan);outSummary->wireError=static_cast<uint32_t>(we);return A690AdmissionError::WireRejected;}
    size_t n=0U;uint64_t digest=0ULL;
    TargetError te=emitA690BatchSubmissionInto(plan.submission(),outPm4,outCap,&n,&digest,plan.batchWorkspace);
    if(te!=TargetError::Ok){wireResetPlan(plan);outSummary->targetError=static_cast<uint32_t>(te);return te==TargetError::BufferOverflow?A690AdmissionError::BufferTooSmall:A690AdmissionError::TargetRejected;}
    if(n>UINT32_MAX)return A690AdmissionError::TargetRejected;
    *outDwords=n;outSummary->pm4Dwords=uint32_t(n);outSummary->pm4Fnv1a64=digest;outSummary->opCount=plan.opCount;outSummary->computeOps=plan.computeCount;outSummary->solidOps=plan.solidCount;outSummary->quadOps=plan.quadCount;
    for(size_t i=0;i<n;){const uint32_t h=outPm4[i];if((h>>28U)==4U){++outSummary->type4Packets;i+=1U+(h&0x7fU);}else{++outSummary->type7Packets;i+=1U+(h&0x3fffU);}}
    return A690AdmissionError::Ok;
}
} // namespace gaokun::a690::admission
#endif
