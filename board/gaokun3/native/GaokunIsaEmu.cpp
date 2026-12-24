// SPDX-License-Identifier: BSD-2-Clause-Patent
// GaokunIsaEmu.cpp: EL1 + EL0 ARMv8.2 -> Apple M1 ISA trap emulator for
// Huawei MateBook E Go (gaokun3, Qualcomm SC8280XP, Cortex-A78C / Cortex-X1C).
//
// SC8280XP has real hardware PAC (paca/pacg), LSE2 (uscat), ILRCPC, FLAGM, DOTPROD,
// AES/PMULL/SHA1/SHA2, but lacks M1-era optional extensions emitted by macOS 27.3:
//   - FEAT_SHA3    : EOR3, BCAX, RAX1, XAR
//   - FEAT_SHA512  : SHA512H, SHA512H2, SHA512SU0, SHA512SU1
//   - FEAT_FCMA    : FCADD (4H/8H/2S/4S/2D), FCMLA (vector & indexed)
//   - FEAT_JSCVT   : FJCVTZS Wd, Dn
//   - FEAT_FRINTTS : FRINT32Z/X, FRINT64Z/X (scalar S/D & vector 2S/4S/2D)
//   - FEAT_FLAGM2  : AXFLAG, XAFLAG
//   - FEAT_DIT     : MRS/MSR DIT, MSR DIT #imm
//   - FEAT_SSBS    : MRS/MSR SSBS, MSR SSBS #imm
//   - FEAT_SB      : SB (0xd50330ff)
//
// All arithmetic is pure integer (never clobbers live NEON/FP registers or FPCR/FPSR)
// and reads/writes XNU's spilled arm_neon_saved_state64_t buffer directly so results
// persist across exception_return.
#include <stdint.h>
#include <stddef.h>

extern "C" {
int copyin(const uint64_t user_addr, void *kernel_addr, size_t nbytes);
uint64_t kvtophys(uint64_t addr);
}

namespace {

// Binary-compatible mirror of XNU arm_saved_state64_t (osfmk/mach/arm/_structs.h).
struct XnuSs64 {
    uint64_t x[29];
    uint64_t fp;
    uint64_t lr;
    uint64_t sp;
    uint64_t pc;
    uint32_t cpsr;
    uint32_t pad;
};

// Binary-compatible mirror of XNU arm_neon_saved_state64_t (osfmk/mach/arm/thread_status.h).
struct XnuNs64 {
    uint64_t q[32][2];
    uint32_t fpsr;
    uint32_t fpcr;
};

static inline uint64_t readGprXzr(const XnuSs64 *ss, uint8_t r) {
    if (r < 29U) return ss->x[r];
    if (r == 29U) return ss->fp;
    if (r == 30U) return ss->lr;
    return 0ULL;
}

static inline void writeGprXzr(XnuSs64 *ss, uint8_t r, uint64_t v) {
    if (r < 29U) ss->x[r] = v;
    else if (r == 29U) ss->fp = v;
    else if (r == 30U) ss->lr = v;
}

static inline int readInsn(uint64_t pc, int isEl1, uint32_t *out) {
    if ((pc & 3ULL) != 0ULL) return -1;
    if (isEl1) {
        if (kvtophys(pc) == 0ULL) return -1;
        *out = *reinterpret_cast<const volatile uint32_t *>(pc);
        return 0;
    }
    return copyin(pc, out, sizeof(*out));
}

// ---- Pure-Integer Bit Helpers (FEAT_SHA3 & FEAT_SHA512) ----
static inline uint64_t ror64(uint64_t x, unsigned n) {
    n &= 63U;
    return (n == 0U) ? x : ((x >> n) | (x << (64U - n)));
}
static inline uint64_t rol64(uint64_t x, unsigned n) {
    n &= 63U;
    return (n == 0U) ? x : ((x << n) | (x >> (64U - n)));
}
static inline uint64_t sha512_s0(uint64_t x) { return ror64(x, 1U) ^ ror64(x, 8U) ^ (x >> 7); }
static inline uint64_t sha512_s1(uint64_t x) { return ror64(x, 19U) ^ ror64(x, 61U) ^ (x >> 6); }
static inline uint64_t sha512_S0(uint64_t x) { return ror64(x, 28U) ^ ror64(x, 34U) ^ ror64(x, 39U); }
static inline uint64_t sha512_S1(uint64_t x) { return ror64(x, 14U) ^ ror64(x, 18U) ^ ror64(x, 41U); }
static inline uint64_t sha512_ch(uint64_t e, uint64_t f, uint64_t g) { return (e & f) ^ ((~e) & g); }
static inline uint64_t sha512_maj(uint64_t a, uint64_t b, uint64_t c) { return (a & b) ^ (a & c) ^ (b & c); }

// ---- Pure-Integer IEEE-754 Helpers (FEAT_FCMA / FEAT_JSCVT / FEAT_FRINTTS) ----
static constexpr uint64_t kF64Inf  = 0x7FF0000000000000ULL;
static constexpr uint64_t kF64QNaN = 0x7FF8000000000000ULL;
static constexpr uint32_t kF32QNaN = 0x7FC00000U;
static constexpr uint16_t kF16QNaN = 0x7E00U;

static inline uint64_t f64Neg(uint64_t a) { return a ^ (1ULL << 63); }
static inline int f64IsNaN(uint64_t a) {
    return ((a & 0x7FF0000000000000ULL) == kF64Inf) && ((a & 0x000FFFFFFFFFFFFFULL) != 0ULL);
}

static inline uint64_t f64PackRne(uint32_t sign, int32_t exp, uint64_t sig56) {
    if (sig56 == 0ULL) return static_cast<uint64_t>(sign) << 63;
    while (sig56 >= (1ULL << 56)) {
        uint64_t sticky = sig56 & 1ULL;
        sig56 = (sig56 >> 1) | sticky;
        exp++;
    }
    while ((sig56 & (1ULL << 55)) == 0ULL) {
        sig56 <<= 1;
        exp--;
    }
    if (exp <= 0) {
        int32_t shift = 1 - exp;
        if (shift >= 57) return static_cast<uint64_t>(sign) << 63;
        uint64_t mask = (1ULL << shift) - 1ULL;
        uint64_t sticky = (sig56 & mask) ? 1ULL : 0ULL;
        sig56 = (sig56 >> shift) | sticky;
        exp = 0;
    }
    uint64_t grs = sig56 & 7ULL;
    uint64_t mant = sig56 >> 3;
    if (grs > 4ULL || (grs == 4ULL && (mant & 1ULL))) {
        mant++;
        if (exp == 0 && (mant & (1ULL << 52))) exp = 1;
        else if (mant >= (1ULL << 53)) { mant >>= 1; exp++; }
    }
    if (exp >= 2047) return (static_cast<uint64_t>(sign) << 63) | kF64Inf;
    return (static_cast<uint64_t>(sign) << 63) | (static_cast<uint64_t>(static_cast<uint32_t>(exp)) << 52) |
           (mant & 0x000FFFFFFFFFFFFFULL);
}

static inline void f64Unpack(uint64_t a, uint32_t *sign, int32_t *exp, uint64_t *sig53) {
    *sign = static_cast<uint32_t>(a >> 63);
    int32_t rawE = static_cast<int32_t>((a >> 52) & 0x7FFU);
    uint64_t f = a & 0x000FFFFFFFFFFFFFULL;
    if (rawE == 0) {
        if (f == 0ULL) { *exp = 0; *sig53 = 0ULL; return; }
        int32_t e = 1;
        while ((f & (1ULL << 52)) == 0ULL) { f <<= 1; e--; }
        *exp = e; *sig53 = f;
    } else {
        *exp = rawE; *sig53 = (1ULL << 52) | f;
    }
}

static inline uint64_t f64Add(uint64_t a, uint64_t b) {
    if (f64IsNaN(a) || f64IsNaN(b)) return kF64QNaN;
    uint32_t sa = static_cast<uint32_t>(a >> 63), sb = static_cast<uint32_t>(b >> 63);
    uint32_t eaR = static_cast<uint32_t>((a >> 52) & 0x7FFU);
    uint32_t ebR = static_cast<uint32_t>((b >> 52) & 0x7FFU);
    if (eaR == 0x7FFU && ebR == 0x7FFU) return (sa == sb) ? a : kF64QNaN;
    if (eaR == 0x7FFU) return a;
    if (ebR == 0x7FFU) return b;
    int32_t ea, eb; uint64_t ma, mb;
    f64Unpack(a, &sa, &ea, &ma);
    f64Unpack(b, &sb, &eb, &mb);
    if (ma == 0ULL && mb == 0ULL) return static_cast<uint64_t>(sa & sb) << 63;
    if (ma == 0ULL) return b;
    if (mb == 0ULL) return a;
    if (ea < eb || (ea == eb && ma < mb)) {
        int32_t te = ea; ea = eb; eb = te;
        uint64_t tm = ma; ma = mb; mb = tm;
        uint32_t ts = sa; sa = sb; sb = ts;
    }
    uint64_t s1 = ma << 3, s2 = mb << 3;
    int32_t diff = ea - eb;
    if (diff >= 57) s2 = (s2 != 0ULL) ? 1ULL : 0ULL;
    else if (diff > 0) {
        uint64_t sticky = (s2 & ((1ULL << diff) - 1ULL)) ? 1ULL : 0ULL;
        s2 = (s2 >> diff) | sticky;
    }
    if (sa == sb) return f64PackRne(sa, ea, s1 + s2);
    uint64_t res = s1 - s2;
    return (res == 0ULL) ? 0ULL : f64PackRne(sa, ea, res);
}

static inline uint64_t f64Mul(uint64_t a, uint64_t b) {
    if (f64IsNaN(a) || f64IsNaN(b)) return kF64QNaN;
    uint32_t sa = static_cast<uint32_t>(a >> 63), sb = static_cast<uint32_t>(b >> 63);
    uint32_t sres = sa ^ sb;
    uint32_t eaR = static_cast<uint32_t>((a >> 52) & 0x7FFU);
    uint32_t ebR = static_cast<uint32_t>((b >> 52) & 0x7FFU);
    uint64_t fa = a & 0x000FFFFFFFFFFFFFULL, fb = b & 0x000FFFFFFFFFFFFFULL;
    int aZ = (eaR == 0U && fa == 0ULL), bZ = (ebR == 0U && fb == 0ULL);
    if ((eaR == 0x7FFU && bZ) || (ebR == 0x7FFU && aZ)) return kF64QNaN;
    if (eaR == 0x7FFU || ebR == 0x7FFU) return (static_cast<uint64_t>(sres) << 63) | kF64Inf;
    if (aZ || bZ) return static_cast<uint64_t>(sres) << 63;
    int32_t ea, eb; uint64_t ma, mb;
    f64Unpack(a, &sa, &ea, &ma);
    f64Unpack(b, &sb, &eb, &mb);
    uint64_t aLo = ma & 0xFFFFFFFFULL, aHi = ma >> 32;
    uint64_t bLo = mb & 0xFFFFFFFFULL, bHi = mb >> 32;
    uint64_t p0 = aLo * bLo, p1 = aLo * bHi, p2 = aHi * bLo, p3 = aHi * bHi;
    uint64_t mid = (p0 >> 32) + (p1 & 0xFFFFFFFFULL) + (p2 & 0xFFFFFFFFULL);
    uint64_t hi = p3 + (p1 >> 32) + (p2 >> 32) + (mid >> 32);
    uint64_t lo = (p0 & 0xFFFFFFFFULL) | (mid << 32);
    int32_t exp = ea + eb - 1023;
    uint64_t sig56;
    if (hi & (1ULL << 41)) {
        uint64_t sticky = (lo & ((1ULL << 50) - 1ULL)) ? 1ULL : 0ULL;
        sig56 = (hi << 14) | (lo >> 50) | sticky;
        exp++;
    } else {
        uint64_t sticky = (lo & ((1ULL << 49) - 1ULL)) ? 1ULL : 0ULL;
        sig56 = (hi << 15) | (lo >> 49) | sticky;
    }
    return f64PackRne(sres, exp, sig56);
}

static inline uint64_t f64Fma(uint64_t acc, uint64_t a, uint64_t b) { return f64Add(acc, f64Mul(a, b)); }

static inline uint64_t f32ToF64(uint32_t f) {
    uint32_t s = f >> 31, e = (f >> 23) & 0xFFU, m = f & 0x7FFFFFU;
    if (e == 0xFFU) return (m != 0U) ? kF64QNaN : ((static_cast<uint64_t>(s) << 63) | kF64Inf);
    if (e == 0U) {
        if (m == 0U) return static_cast<uint64_t>(s) << 63;
        int32_t exp = 1023 - 126;
        while ((m & 0x800000U) == 0U) { m <<= 1; exp--; }
        return (static_cast<uint64_t>(s) << 63) | (static_cast<uint64_t>(static_cast<uint32_t>(exp)) << 52) |
               (static_cast<uint64_t>(m & 0x7FFFFFU) << 29);
    }
    return (static_cast<uint64_t>(s) << 63) | (static_cast<uint64_t>(e + 896U) << 52) | (static_cast<uint64_t>(m) << 29);
}

static inline uint32_t f64ToF32(uint64_t d) {
    if (f64IsNaN(d)) return kF32QNaN;
    uint32_t s = static_cast<uint32_t>(d >> 63);
    int32_t e = static_cast<int32_t>((d >> 52) & 0x7FFU);
    uint64_t m = d & 0x000FFFFFFFFFFFFFULL;
    if (e == 2047) return (s << 31) | 0x7F800000U;
    if (e == 0) return s << 31;
    int32_t e32 = e - 896;
    uint64_t sig26 = ((1ULL << 52) | m) >> 26;
    if (((1ULL << 52) | m) & ((1ULL << 26) - 1ULL)) sig26 |= 1ULL;
    if (e32 <= 0) {
        int32_t sh = 1 - e32;
        if (sh >= 28) return s << 31;
        uint64_t st = (sig26 & ((1ULL << sh) - 1ULL)) ? 1ULL : 0ULL;
        sig26 = (sig26 >> sh) | st;
        e32 = 0;
    }
    uint64_t grs = sig26 & 7ULL;
    uint32_t mant = static_cast<uint32_t>(sig26 >> 3);
    if (grs > 4ULL || (grs == 4ULL && (mant & 1U))) {
        mant++;
        if (e32 == 0 && (mant & (1U << 23))) e32 = 1;
        else if (mant >= (1U << 24)) { mant >>= 1; e32++; }
    }
    if (e32 >= 255) return (s << 31) | 0x7F800000U;
    return (s << 31) | (static_cast<uint32_t>(e32) << 23) | (mant & 0x7FFFFFU);
}

static inline uint64_t f16ToF64(uint16_t h) {
    uint32_t s = static_cast<uint32_t>(h >> 15), e = (h >> 10) & 0x1FU, m = h & 0x3FFU;
    if (e == 31U) return (m != 0U) ? kF64QNaN : ((static_cast<uint64_t>(s) << 63) | kF64Inf);
    if (e == 0U) {
        if (m == 0U) return static_cast<uint64_t>(s) << 63;
        int32_t exp = 1023 - 14;
        while ((m & 0x400U) == 0U) { m <<= 1; exp--; }
        return (static_cast<uint64_t>(s) << 63) | (static_cast<uint64_t>(static_cast<uint32_t>(exp)) << 52) |
               (static_cast<uint64_t>(m & 0x3FFU) << 42);
    }
    return (static_cast<uint64_t>(s) << 63) | (static_cast<uint64_t>(e + 1008U) << 52) | (static_cast<uint64_t>(m) << 42);
}

static inline uint16_t f64ToF16(uint64_t d) {
    if (f64IsNaN(d)) return kF16QNaN;
    uint32_t s = static_cast<uint32_t>(d >> 63);
    int32_t e = static_cast<int32_t>((d >> 52) & 0x7FFU);
    uint64_t m = d & 0x000FFFFFFFFFFFFFULL;
    if (e == 2047) return static_cast<uint16_t>((s << 15) | 0x7C00U);
    if (e == 0) return static_cast<uint16_t>(s << 15);
    int32_t e16 = e - 1008;
    uint64_t sig13 = ((1ULL << 52) | m) >> 39;
    if (((1ULL << 52) | m) & ((1ULL << 39) - 1ULL)) sig13 |= 1ULL;
    if (e16 <= 0) {
        int32_t sh = 1 - e16;
        if (sh >= 15) return static_cast<uint16_t>(s << 15);
        uint64_t st = (sig13 & ((1ULL << sh) - 1ULL)) ? 1ULL : 0ULL;
        sig13 = (sig13 >> sh) | st;
        e16 = 0;
    }
    uint64_t grs = sig13 & 7ULL;
    uint32_t mant = static_cast<uint32_t>(sig13 >> 3);
    if (grs > 4ULL || (grs == 4ULL && (mant & 1U))) {
        mant++;
        if (e16 == 0 && (mant & (1U << 10))) e16 = 1;
        else if (mant >= (1U << 11)) { mant >>= 1; e16++; }
    }
    if (e16 >= 31) return static_cast<uint16_t>((s << 15) | 0x7C00U);
    return static_cast<uint16_t>((s << 15) | (static_cast<uint32_t>(e16) << 10) | (mant & 0x3FFU));
}

static inline uint64_t vecGetF64(const uint64_t v[2], uint8_t sz, unsigned idx) {
    if (sz == 1U) {
        uint16_t h = static_cast<uint16_t>((v[idx >> 2] >> ((idx & 3U) * 16U)) & 0xFFFFU);
        return f16ToF64(h);
    }
    if (sz == 2U) {
        uint32_t s = static_cast<uint32_t>((v[idx >> 1] >> ((idx & 1U) * 32U)) & 0xFFFFFFFFU);
        return f32ToF64(s);
    }
    return v[idx & 1U];
}

static inline void vecSetF64(uint64_t v[2], uint8_t sz, unsigned idx, uint64_t d) {
    if (sz == 1U) {
        unsigned sh = (idx & 3U) * 16U;
        v[idx >> 2] = (v[idx >> 2] & ~(0xFFFFULL << sh)) | (static_cast<uint64_t>(f64ToF16(d)) << sh);
    } else if (sz == 2U) {
        unsigned sh = (idx & 1U) * 32U;
        v[idx >> 1] = (v[idx >> 1] & ~(0xFFFFFFFFULL << sh)) | (static_cast<uint64_t>(f64ToF32(d)) << sh);
    } else {
        v[idx & 1U] = d;
    }
}

static inline void execFcadd(uint64_t vd[2], const uint64_t vn[2], const uint64_t vm[2],
                             uint8_t q, uint8_t sz, uint8_t rot) {
    unsigned esize = (sz == 1U) ? 16U : (sz == 2U ? 32U : 64U);
    unsigned pairs = (q ? 128U : 64U) / (2U * esize);
    uint64_t out[2] = { 0ULL, 0ULL };
    for (unsigned e = 0U; e < pairs; ++e) {
        uint64_t nr = vecGetF64(vn, sz, 2U * e), ni = vecGetF64(vn, sz, 2U * e + 1U);
        uint64_t mr = vecGetF64(vm, sz, 2U * e), mi = vecGetF64(vm, sz, 2U * e + 1U);
        uint64_t rr = (rot == 1U) ? f64Add(nr, f64Neg(mi)) : f64Add(nr, mi);
        uint64_t ri = (rot == 1U) ? f64Add(ni, mr)         : f64Add(ni, f64Neg(mr));
        vecSetF64(out, sz, 2U * e, rr);
        vecSetF64(out, sz, 2U * e + 1U, ri);
    }
    vd[0] = out[0];
    vd[1] = q ? out[1] : 0ULL;
}

static inline void execFcmla(uint64_t vd[2], const uint64_t vn[2], const uint64_t vm[2],
                             uint8_t q, uint8_t sz, uint8_t rot, int indexed, uint8_t elemIdx) {
    unsigned esize = (sz == 1U) ? 16U : (sz == 2U ? 32U : 64U);
    unsigned pairs = (q ? 128U : 64U) / (2U * esize);
    uint64_t out[2] = { 0ULL, 0ULL };
    for (unsigned e = 0U; e < pairs; ++e) {
        uint64_t dr = vecGetF64(vd, sz, 2U * e), di = vecGetF64(vd, sz, 2U * e + 1U);
        uint64_t nr = vecGetF64(vn, sz, 2U * e), ni = vecGetF64(vn, sz, 2U * e + 1U);
        unsigned mp = indexed ? static_cast<unsigned>(elemIdx) : e;
        uint64_t mr = vecGetF64(vm, sz, 2U * mp), mi = vecGetF64(vm, sz, 2U * mp + 1U);
        uint64_t rr, ri;
        switch (rot & 3U) {
        case 0U: rr = f64Fma(dr, nr, mr);         ri = f64Fma(di, nr, mi);         break;
        case 1U: rr = f64Fma(dr, f64Neg(ni), mi); ri = f64Fma(di, ni, mr);         break;
        case 2U: rr = f64Fma(dr, f64Neg(nr), mr); ri = f64Fma(di, f64Neg(nr), mi); break;
        default: rr = f64Fma(dr, ni, mi);         ri = f64Fma(di, f64Neg(ni), mr); break;
        }
        vecSetF64(out, sz, 2U * e, rr);
        vecSetF64(out, sz, 2U * e + 1U, ri);
    }
    vd[0] = out[0];
    vd[1] = q ? out[1] : 0ULL;
}

static inline void execFjcvtzs(uint64_t dnBits, uint32_t *outW, uint32_t *outZ) {
    uint32_t sign = static_cast<uint32_t>(dnBits >> 63);
    uint32_t rawE = static_cast<uint32_t>((dnBits >> 52) & 0x7FFU);
    uint64_t frac = dnBits & 0x000FFFFFFFFFFFFFULL;
    if (rawE == 0x7FFU) { *outW = 0U; *outZ = 0U; return; }
    if (rawE == 0U) { *outW = 0U; *outZ = (dnBits == 0ULL) ? 1U : 0U; return; }
    int32_t exp = static_cast<int32_t>(rawE) - 1023;
    if (exp < 0 || exp >= 84) { *outW = 0U; *outZ = 0U; return; }
    uint64_t sig = (1ULL << 52) | frac;
    uint64_t mag64;
    int hasFrac = 0;
    if (exp < 52) {
        unsigned rsh = static_cast<unsigned>(52 - exp);
        mag64 = sig >> rsh;
        hasFrac = ((sig & ((1ULL << rsh) - 1ULL)) != 0ULL) ? 1 : 0;
    } else {
        mag64 = sig << static_cast<unsigned>(exp - 52);
    }
    uint32_t mag32 = static_cast<uint32_t>(mag64 & 0xFFFFFFFFULL);
    *outW = sign ? static_cast<uint32_t>(0U - mag32) : mag32;
    int inRange = (!sign) ? (exp < 31) : ((exp < 31) || (exp == 31 && frac == 0ULL));
    *outZ = (!hasFrac && inRange) ? 1U : 0U;
}

// ---- Pure-Integer FEAT_FRINTTS (FRINT32Z/X, FRINT64Z/X) ----
// ARM DDI 0487 FPToInt / FRINT{32,64}{Z,X}: round to integer; if out of signed
// 32-bit/64-bit range or NaN/Inf, return -2^(intsize-1) (encoded as float).
static inline uint64_t f64FrintTs(uint64_t a, int is64b, int useFpcr, uint32_t fpcr) {
    // Out-of-range / NaN / Inf sentinel: -2^31 (-2147483648.0) or -2^63 (-9223372036854775808.0)
    const uint64_t sentinel = is64b ? 0xC3E0000000000000ULL : 0xC1E0000000000000ULL;
    const int32_t limitExp = is64b ? 63 : 31;
    uint32_t sign = static_cast<uint32_t>(a >> 63);
    int32_t rawE = static_cast<int32_t>((a >> 52) & 0x7FFU);
    uint64_t frac = a & 0x000FFFFFFFFFFFFFULL;
    if (rawE == 0x7FF) return sentinel; // Inf or NaN
    if (rawE == 0 && frac == 0ULL) return a; // preserve +/-0.0
    int32_t exp = rawE - 1023;
    // RMode: 0=RN (tie even), 1=RP (+inf), 2=RM (-inf), 3=RZ (toward zero)
    uint32_t rmode = useFpcr ? ((fpcr >> 22) & 3U) : 3U;
    if (exp >= limitExp) {
        // Exact -2^(limitExp) is in range; anything larger or positive >= 2^(limitExp) saturates to sentinel.
        if (sign && exp == limitExp && frac == 0ULL) return a;
        return sentinel;
    }
    if (exp >= 52) return a; // Already exact integer and < 2^63
    uint64_t sig = (rawE == 0) ? frac : ((1ULL << 52) | frac);
    uint64_t intPart = 0ULL;
    uint64_t rem = 0ULL;
    uint64_t half = 0ULL;
    if (exp < 0) {
        intPart = 0ULL;
        rem = (sig != 0ULL) ? 1ULL : 0ULL;
        if (exp == -1) {
            // 0.5 <= |a| < 1.0: exact half iff frac == 0
            half = (frac == 0ULL) ? 1ULL : 2ULL; // 1 = exact half, 2 = > half
        } else {
            half = 0ULL; // < half
        }
    } else {
        unsigned fracBits = static_cast<unsigned>(52 - exp);
        intPart = sig >> fracBits;
        uint64_t fracMask = (1ULL << fracBits) - 1ULL;
        uint64_t fbits = sig & fracMask;
        rem = (fbits != 0ULL) ? 1ULL : 0ULL;
        uint64_t hbit = 1ULL << (fracBits - 1U);
        if (fbits == hbit) half = 1ULL;
        else if (fbits > hbit) half = 2ULL;
        else half = 0ULL;
    }
    int inc = 0;
    if (rem) {
        if (rmode == 0U) inc = (half == 2ULL) || (half == 1ULL && (intPart & 1ULL));
        else if (rmode == 1U) inc = !sign;
        else if (rmode == 2U) inc = static_cast<int>(sign);
    }
    uint64_t mag = intPart + static_cast<uint64_t>(inc);
    if (mag == 0ULL) return static_cast<uint64_t>(sign) << 63;
    // Check post-rounding overflow (e.g., 2^31 - 0.1 rounded up to 2^31)
    uint64_t maxPos = is64b ? 0x7FFFFFFFFFFFFFFFULL : 0x7FFFFFFFULL;
    uint64_t maxNeg = is64b ? 0x8000000000000000ULL : 0x80000000ULL;
    if ((!sign && mag > maxPos) || (sign && mag > maxNeg)) return sentinel;
    // Pack exact integer `mag` (1 <= mag <= 2^63) into IEEE-754 double
    int msb = 63 - __builtin_clzll(mag);
    uint64_t mant;
    if (msb <= 52) mant = (mag << (52 - msb)) & 0x000FFFFFFFFFFFFFULL;
    else           mant = (mag >> (msb - 52)) & 0x000FFFFFFFFFFFFFULL;
    return (static_cast<uint64_t>(sign) << 63) |
           (static_cast<uint64_t>(static_cast<uint32_t>(msb + 1023)) << 52) | mant;
}

static volatile uint64_t gSha3Count = 0;
static volatile uint64_t gOtherCount = 0;

} // namespace

extern "C" int gaokun_isa_emu_sleh(void *arm_saved_state64, void *arm_neon_state64,
                                   uint64_t esr, int is_el1) {
    if (!arm_saved_state64) return 0;
    uint32_t ec = static_cast<uint32_t>((esr >> 26) & 0x3FU);
    if (ec != 0x00U) return 0; // ESR_EC_UNCATEGORIZED only

    auto *ss = static_cast<XnuSs64 *>(arm_saved_state64);
    auto *ns = static_cast<XnuNs64 *>(arm_neon_state64);
    uint64_t pc = ss->pc;
    uint32_t insn = 0U;
    if (readInsn(pc, is_el1, &insn) != 0) return 0;

    uint8_t top = static_cast<uint8_t>(insn >> 24);
    uint8_t rd = static_cast<uint8_t>(insn & 31U);
    uint8_t rn = static_cast<uint8_t>((insn >> 5) & 31U);
    uint8_t rm = static_cast<uint8_t>((insn >> 16) & 31U);

    // 1. FEAT_SHA3 (EOR3 / BCAX / RAX1 / XAR) & FEAT_SHA512 (SHA512H / H2 / SU0 / SU1)
    if (top == 0xCEU) {
        if (!ns) return 0;
        uint64_t (*q)[2] = ns->q;
        uint64_t out[2];
        if ((insn & 0xFFE08000U) == 0xCE000000U) { // EOR3
            uint8_t ra = static_cast<uint8_t>((insn >> 10) & 31U);
            out[0] = q[rn][0] ^ q[rm][0] ^ q[ra][0];
            out[1] = q[rn][1] ^ q[rm][1] ^ q[ra][1];
        } else if ((insn & 0xFFE08000U) == 0xCE200000U) { // BCAX
            uint8_t ra = static_cast<uint8_t>((insn >> 10) & 31U);
            out[0] = q[rn][0] ^ (q[rm][0] & ~q[ra][0]);
            out[1] = q[rn][1] ^ (q[rm][1] & ~q[ra][1]);
        } else if ((insn & 0xFFE00000U) == 0xCE800000U) { // XAR
            unsigned imm6 = (insn >> 10) & 63U;
            out[0] = ror64(q[rn][0] ^ q[rm][0], imm6);
            out[1] = ror64(q[rn][1] ^ q[rm][1], imm6);
        } else if ((insn & 0xFFE0F000U) == 0xCE608000U) {
            uint32_t op2 = (insn >> 10) & 3U;
            if (op2 == 3U) { // RAX1
                out[0] = q[rn][0] ^ rol64(q[rm][0], 1U);
                out[1] = q[rn][1] ^ rol64(q[rm][1], 1U);
            } else if (op2 == 0U) { // SHA512H
                uint64_t x0 = q[rd][0], x1 = q[rd][1], y0 = q[rn][0], y1 = q[rn][1];
                uint64_t w0 = q[rm][0], w1 = q[rm][1];
                uint64_t v1 = x1 + sha512_S1(w1) + sha512_ch(w1, y0, y1);
                uint64_t e1 = v1 + w0;
                out[0] = x0 + sha512_S1(e1) + sha512_ch(e1, w1, y0);
                out[1] = v1;
            } else if (op2 == 1U) { // SHA512H2
                uint64_t x0 = q[rd][0], x1 = q[rd][1], y0 = q[rn][0];
                uint64_t w0 = q[rm][0], w1 = q[rm][1];
                uint64_t v1 = x1 + sha512_S0(w0) + sha512_maj(w0, w1, y0);
                out[0] = x0 + sha512_S0(v1) + sha512_maj(v1, w0, w1);
                out[1] = v1;
            } else { // SHA512SU1
                out[0] = q[rd][0] + sha512_s1(q[rn][0]) + q[rm][0];
                out[1] = q[rd][1] + sha512_s1(q[rn][1]) + q[rm][1];
            }
        } else if ((insn & 0xFFFFFC00U) == 0xCEC08000U) { // SHA512SU0
            out[0] = q[rd][0] + sha512_s0(q[rd][1]);
            out[1] = q[rd][1] + sha512_s0(q[rn][0]);
        } else {
            return 0;
        }
        q[rd][0] = out[0];
        q[rd][1] = out[1];
        ss->pc = pc + 4ULL;
        __atomic_add_fetch(&gSha3Count, 1ULL, __ATOMIC_RELAXED);
        return 1;
    }

    // 2. System / PSTATE: SB, DIT, SSBS, AXFLAG, XAFLAG
    if (top == 0xD5U) {
        if (insn == 0xD50330FFU) { // SB
            __asm__ volatile("dsb sy\n isb" ::: "memory");
            ss->pc = pc + 4ULL;
            __atomic_add_fetch(&gOtherCount, 1ULL, __ATOMIC_RELAXED);
            return 1;
        }
        if (insn == 0xD500405FU) { // AXFLAG
            uint32_t c = (ss->cpsr >> 29) & 1U;
            uint32_t z = (ss->cpsr >> 30) & 1U;
            uint32_t v = (ss->cpsr >> 28) & 1U;
            uint32_t nz = z | c;
            uint32_t nc = c & (v ^ 1U);
            ss->cpsr = (ss->cpsr & ~0xF0000000U) | (nz << 30) | (nc << 29);
            ss->pc = pc + 4ULL;
            __atomic_add_fetch(&gOtherCount, 1ULL, __ATOMIC_RELAXED);
            return 1;
        }
        if (insn == 0xD500403FU) { // XAFLAG
            uint32_t c = (ss->cpsr >> 29) & 1U;
            uint32_t z = (ss->cpsr >> 30) & 1U;
            uint32_t nn = (c ^ 1U) & (z ^ 1U);
            uint32_t nz = z & c;
            uint32_t nc = c | z;
            uint32_t nv = (c ^ 1U) & z;
            ss->cpsr = (ss->cpsr & ~0xF0000000U) | (nn << 31) | (nz << 30) | (nc << 29) | (nv << 28);
            ss->pc = pc + 4ULL;
            __atomic_add_fetch(&gOtherCount, 1ULL, __ATOMIC_RELAXED);
            return 1;
        }
        if ((insn & 0xFFFFFFE0U) == 0xD53B42A0U) { // MRS Xd, DIT
            writeGprXzr(ss, rd, (ss->cpsr & (1U << 24)) ? (1ULL << 24) : 0ULL);
            ss->pc = pc + 4ULL;
            __atomic_add_fetch(&gOtherCount, 1ULL, __ATOMIC_RELAXED);
            return 1;
        }
        if ((insn & 0xFFFFFFE0U) == 0xD51B42A0U) { // MSR DIT, Xd
            if (readGprXzr(ss, rd) & (1ULL << 24)) ss->cpsr |= (1U << 24);
            else                                   ss->cpsr &= ~(1U << 24);
            ss->pc = pc + 4ULL;
            __atomic_add_fetch(&gOtherCount, 1ULL, __ATOMIC_RELAXED);
            return 1;
        }
        if ((insn & 0xFFFFF0FFU) == 0xD503405FU) { // MSR DIT, #imm
            if ((insn >> 8) & 1U) ss->cpsr |= (1U << 24);
            else                  ss->cpsr &= ~(1U << 24);
            ss->pc = pc + 4ULL;
            __atomic_add_fetch(&gOtherCount, 1ULL, __ATOMIC_RELAXED);
            return 1;
        }
        if ((insn & 0xFFFFFFE0U) == 0xD53B42C0U) { // MRS Xd, SSBS
            writeGprXzr(ss, rd, (ss->cpsr & (1U << 12)) ? (1ULL << 12) : 0ULL);
            ss->pc = pc + 4ULL;
            __atomic_add_fetch(&gOtherCount, 1ULL, __ATOMIC_RELAXED);
            return 1;
        }
        if ((insn & 0xFFFFFFE0U) == 0xD51B42C0U) { // MSR SSBS, Xd
            if (readGprXzr(ss, rd) & (1ULL << 12)) ss->cpsr |= (1U << 12);
            else                                   ss->cpsr &= ~(1U << 12);
            ss->pc = pc + 4ULL;
            __atomic_add_fetch(&gOtherCount, 1ULL, __ATOMIC_RELAXED);
            return 1;
        }
        if ((insn & 0xFFFFF0FFU) == 0xD503403FU) { // MSR SSBS, #imm
            if ((insn >> 8) & 1U) ss->cpsr |= (1U << 12);
            else                  ss->cpsr &= ~(1U << 12);
            ss->pc = pc + 4ULL;
            __atomic_add_fetch(&gOtherCount, 1ULL, __ATOMIC_RELAXED);
            return 1;
        }
        return 0;
    }

    // 3. Scalar FP: FJCVTZS & FRINT32Z/X / FRINT64Z/X
    if (top == 0x1EU) {
        if (!ns) return 0;
        if ((insn & 0xFFFFFC00U) == 0x1E7E0000U) { // FJCVTZS Wd, Dn
            uint32_t resW = 0U, resZ = 0U;
            execFjcvtzs(ns->q[rn][0], &resW, &resZ);
            writeGprXzr(ss, rd, static_cast<uint64_t>(resW));
            ss->cpsr = (ss->cpsr & ~0xF0000000U) | (resZ ? 0x40000000U : 0U);
            ss->pc = pc + 4ULL;
            __atomic_add_fetch(&gOtherCount, 1ULL, __ATOMIC_RELAXED);
            return 1;
        }
        if ((insn & 0xFFBE7C00U) == 0x1E284000U) { // FRINT{32,64}{Z,X} Sd/Dd, Sn/Dn
            int isF64 = static_cast<int>((insn >> 22) & 1U);
            int is64b = static_cast<int>((insn >> 16) & 1U);
            int isX   = static_cast<int>((insn >> 15) & 1U);
            uint64_t inD = isF64 ? ns->q[rn][0] : f32ToF64(static_cast<uint32_t>(ns->q[rn][0]));
            uint64_t outD = f64FrintTs(inD, is64b, isX, ns->fpcr);
            ns->q[rd][0] = isF64 ? outD : static_cast<uint64_t>(f64ToF32(outD));
            ns->q[rd][1] = 0ULL;
            ss->pc = pc + 4ULL;
            __atomic_add_fetch(&gOtherCount, 1ULL, __ATOMIC_RELAXED);
            return 1;
        }
        return 0;
    }

    // 4. Vector FRINT{32,64}{Z,X} (2S / 4S / 2D)
    if ((insn & 0x9FBFEC00U) == 0x0E21E800U) {
        if (!ns) return 0;
        uint8_t qbit = static_cast<uint8_t>((insn >> 30) & 1U);
        int isX      = static_cast<int>((insn >> 29) & 1U);
        int isF64    = static_cast<int>((insn >> 22) & 1U);
        int is64b    = static_cast<int>((insn >> 12) & 1U);
        if (isF64 && !qbit) return 0;
        uint64_t out[2] = { 0ULL, 0ULL };
        if (isF64) {
            out[0] = f64FrintTs(ns->q[rn][0], is64b, isX, ns->fpcr);
            out[1] = f64FrintTs(ns->q[rn][1], is64b, isX, ns->fpcr);
        } else {
            unsigned lanes = qbit ? 4U : 2U;
            for (unsigned i = 0U; i < lanes; ++i) {
                uint32_t s = static_cast<uint32_t>((ns->q[rn][i >> 1] >> ((i & 1U) * 32U)) & 0xFFFFFFFFU);
                uint32_t r = f64ToF32(f64FrintTs(f32ToF64(s), is64b, isX, ns->fpcr));
                out[i >> 1] |= static_cast<uint64_t>(r) << ((i & 1U) * 32U);
            }
        }
        ns->q[rd][0] = out[0];
        ns->q[rd][1] = qbit ? out[1] : 0ULL;
        ss->pc = pc + 4ULL;
        __atomic_add_fetch(&gOtherCount, 1ULL, __ATOMIC_RELAXED);
        return 1;
    }

    // 5. FEAT_FCMA: FCADD & FCMLA (vector)
    if (top == 0x2EU || top == 0x6EU) {
        if (!ns) return 0;
        if ((insn & 0xBF20EC00U) == 0x2E00E400U) { // FCADD
            uint8_t qbit = static_cast<uint8_t>((insn >> 30) & 1U);
            uint8_t sz   = static_cast<uint8_t>((insn >> 22) & 3U);
            if (sz >= 1U && !(qbit == 0U && sz == 3U)) {
                uint8_t rot = ((insn >> 12) & 1U) ? 3U : 1U;
                execFcadd(ns->q[rd], ns->q[rn], ns->q[rm], qbit, sz, rot);
                ss->pc = pc + 4ULL;
                __atomic_add_fetch(&gOtherCount, 1ULL, __ATOMIC_RELAXED);
                return 1;
            }
        } else if ((insn & 0xBF20E400U) == 0x2E00C400U) { // FCMLA vector
            uint8_t qbit = static_cast<uint8_t>((insn >> 30) & 1U);
            uint8_t sz   = static_cast<uint8_t>((insn >> 22) & 3U);
            if (sz >= 1U && !(qbit == 0U && sz == 3U)) {
                uint8_t rot = static_cast<uint8_t>((insn >> 11) & 3U);
                execFcmla(ns->q[rd], ns->q[rn], ns->q[rm], qbit, sz, rot, 0, 0U);
                ss->pc = pc + 4ULL;
                __atomic_add_fetch(&gOtherCount, 1ULL, __ATOMIC_RELAXED);
                return 1;
            }
        }
        return 0;
    }

    // 6. FEAT_FCMA: FCMLA (indexed)
    if (top == 0x2FU || top == 0x6FU) {
        if (!ns) return 0;
        if ((insn & 0xBF009400U) == 0x2F001000U) {
            uint8_t qbit = static_cast<uint8_t>((insn >> 30) & 1U);
            uint8_t sz   = static_cast<uint8_t>((insn >> 22) & 3U);
            uint8_t l    = static_cast<uint8_t>((insn >> 21) & 1U);
            uint8_t m    = static_cast<uint8_t>((insn >> 20) & 1U);
            uint8_t h    = static_cast<uint8_t>((insn >> 11) & 1U);
            uint8_t vrm  = static_cast<uint8_t>((static_cast<unsigned>(m) << 4) | ((insn >> 16) & 0xFU));
            uint8_t rot  = static_cast<uint8_t>((insn >> 13) & 3U);
            if (sz == 1U && (qbit == 1U || h == 0U)) {
                execFcmla(ns->q[rd], ns->q[rn], ns->q[vrm], qbit, 1U, rot, 1, static_cast<uint8_t>((h << 1) | l));
                ss->pc = pc + 4ULL;
                __atomic_add_fetch(&gOtherCount, 1ULL, __ATOMIC_RELAXED);
                return 1;
            }
            if (sz == 2U && qbit == 1U && l == 0U) {
                execFcmla(ns->q[rd], ns->q[rn], ns->q[vrm], 1U, 2U, rot, 1, h);
                ss->pc = pc + 4ULL;
                __atomic_add_fetch(&gOtherCount, 1ULL, __ATOMIC_RELAXED);
                return 1;
            }
        }
        return 0;
    }

    return 0;
}
