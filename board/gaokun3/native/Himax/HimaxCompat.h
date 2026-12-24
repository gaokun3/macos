// SPDX-License-Identifier: GPL-2.0-only
// ABI for the scalar, integer-only gaokun3-dev HX83121A solver.
#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <limits.h>
#include <string.h>

typedef uint8_t u8;
typedef int8_t s8;
typedef uint16_t u16;
typedef int16_t s16;
typedef uint32_t u32;
typedef int32_t s32;
typedef uint64_t u64;
typedef int64_t s64;
struct input_mt_pos { s16 x, y; };
#define U8_MAX 255U
#define SZ_64K 65536U
#define READ_ONCE(v) (v)
#define le16_to_cpup(p) (*(p))
#define min_t(t,a,b) __extension__ ({t _hxlo=(t)(a),_hxhi=(t)(b);_hxlo<_hxhi?_hxlo:_hxhi;})
#define max_t(t,a,b) __extension__ ({t _hxa=(t)(a),_hxb=(t)(b);_hxa>_hxb?_hxa:_hxb;})
#ifndef min
#define min(a,b) min_t(__typeof__((a)+(b)),a,b)
#endif
#ifndef max
#define max(a,b) max_t(__typeof__((a)+(b)),a,b)
#endif
#define clamp_t(t,v,l,h) min_t(t,max_t(t,v,l),h)
#define clamp_val(v,l,h) clamp_t(__typeof__(v),v,l,h)
#define swap(a,b) do {__typeof__(a) _saved=(a); (a)=(b); (b)=_saved;} while(0)
#define DIV_ROUND_CLOSEST(n,d) (((n) + ((n)<0?-(d)/2:(d)/2))/(d))
#define div64_u64(n,d) ((u64)(n)/(u64)(d))
#ifndef abs
#define abs(n) __builtin_abs(n)
#endif
static inline u32 int_sqrt64(u64 n) {
    u64 a=0;
    for(u64 k=1ULL<<62;k;k>>=2) {
        if(n>=a+k) {n-=a+k;a=(a>>1)+k;}
        else a>>=1;
    }
    return (u32)a;
}
