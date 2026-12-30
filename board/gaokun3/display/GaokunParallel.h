// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
// All participants have returned before the caller can drop the mapping.
// False means no callback ran. It is then safe to use the original loop.
using GaokunSlice = void (*)(void *, unsigned);
enum : unsigned { GkFlush, GkRotate, GkImport, GkAcquire, GkPhases };
// Keep the original D38 import range policy under rollback (gk-par-perproc=0).
// By default (gk-par-perproc=1), unblock GkImport during active per-process
// GPU submits and cover page-aligned >= 2 MiB (4 x 512 KiB) window/frame
// surfaces up to 256 MiB (512 slices) while keeping < 2 MiB synchronous.
constexpr unsigned gkLiveMask=(1u<<GkFlush)|(1u<<GkAcquire);
constexpr unsigned gkImportMask=1u<<GkImport;
constexpr unsigned gkParallelMinSlices=4u;
constexpr unsigned gkParallelMaxSlices=1024u;
constexpr unsigned long long gkParallelImportChunkBytes=512ull*1024ull;
constexpr unsigned long long gkParallelImportMinBytes=
    gkParallelImportChunkBytes*gkParallelMinSlices; // 2 MiB
constexpr unsigned long long gkParallelImportMaxBytes=256ull*1024ull*1024ull;
constexpr unsigned long long gkFrameBytes=2560ull*1600*8;
constexpr unsigned gaokunImportSliceCount(unsigned long long bytes) {
    if(bytes<gkParallelImportMinBytes || bytes>gkParallelImportMaxBytes)return 0u;
    return static_cast<unsigned>((bytes+gkParallelImportChunkBytes-1ull)/
                                 gkParallelImportChunkBytes);
}
static_assert(gkParallelImportMinBytes==2ull*1024ull*1024ull);
static_assert(gkParallelImportChunkBytes<gkParallelImportMinBytes);
static_assert(gaokunImportSliceCount(gkParallelImportMinBytes)==gkParallelMinSlices);
static_assert(gaokunImportSliceCount(gkParallelImportMaxBytes)<=gkParallelMaxSlices);
constexpr bool gaokunImportRange(unsigned mask,unsigned long long offset,unsigned long long bytes,
                                 bool perProcActive=false,bool allowPerProc=true) {
    if(!(mask&gkImportMask))return false;
    const bool live=(mask&(1u<<GkAcquire))!=0u;
    if(live && mask!=(gkLiveMask|gkImportMask))return false;
    if(!allowPerProc) {
        if(perProcActive)return false;
        if(live)return !offset && bytes==gkFrameBytes;
        return bytes>=4ull*1024ull*1024ull && bytes<=gkParallelImportMaxBytes &&
               !((offset|bytes)&4095ull) && offset<=~0ull-bytes;
    }
    return bytes>=gkParallelImportMinBytes && bytes<=gkParallelImportMaxBytes &&
           !((offset|bytes)&4095ull) && offset<=~0ull-bytes;
}
extern "C" bool gaokun_parallel_import_range(unsigned long long,unsigned long long);
extern "C" bool gaokun_parallel_frame_imports(bool);
extern "C" bool gaokun_parallel_run(unsigned, unsigned, GaokunSlice, void *);
template<class Action>
inline bool gaokunParallel(unsigned phase,unsigned count,Action &fn) {
    return gaokun_parallel_run(phase,count,[](void *p,unsigned i) {
        (*static_cast<Action *>(p))(i);
    },&fn);
}
