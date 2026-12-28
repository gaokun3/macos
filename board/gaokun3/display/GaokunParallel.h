// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
// All participants have returned before the caller can drop the mapping.
// False means no callback ran. It is then safe to use the original loop.
using GaokunSlice = void (*)(void *, unsigned);
enum : unsigned { GkFlush, GkRotate, GkImport, GkAcquire, GkPhases };
// Keep the original D38 import range policy. With live rotation, limit the
// shared workers to a complete 2560x1600 RGhA pass, including the short tail.
constexpr unsigned gkLiveMask=(1u<<GkFlush)|(1u<<GkAcquire);
constexpr unsigned gkImportMask=1u<<GkImport;
constexpr unsigned long long gkFrameBytes=2560ull*1600*8;
constexpr bool gaokunImportRange(unsigned mask,unsigned long long offset,unsigned long long bytes,
                                 bool perProcActive=false) {
    return !perProcActive && (mask&gkImportMask) && (!(mask&(1u<<GkAcquire)) ||
           (mask==(gkLiveMask|gkImportMask) && !offset && bytes==gkFrameBytes));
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
