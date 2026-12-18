// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
// All participants have returned before the caller can drop the mapping.
// False means no callback ran. It is then safe to use the original loop.
using GaokunSlice = void (*)(void *, unsigned);
enum : unsigned { GkFlush, GkRotate, GkImport, GkPhases };
extern "C" bool gaokun_parallel_run(unsigned, unsigned, GaokunSlice, void *);
template<class Action>
inline bool gaokunParallel(unsigned phase,unsigned count,Action &fn) {
    return gaokun_parallel_run(phase,count,[](void *p,unsigned i) {
        (*static_cast<Action *>(p))(i);
    },&fn);
}
