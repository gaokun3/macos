# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Exercise the arithmetic from the vector patch against native JSCVT or an integer reference."""
from pathlib import Path
import platform
import re
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
PATCH = ROOT / "board/gaokun3/patches/xnu/fast-fjcvtzs.patch"
ASM = "\n".join(line[1:] for line in PATCH.read_text().splitlines()
                if line.startswith("+") and not line.startswith("+++"))


class FastConversion(unittest.TestCase):
    def test_guards_and_tables(self):
        recipe = (ROOT / "tools/_lib/device.py").read_text()
        self.assertLess(recipe.index('"fast-timebase-traps.patch"'), recipe.index('"fast-fjcvtzs.patch"'))
        self.assertIn('"fjcvtzs-fast-trap"', ASM)
        self.assertIn('CPACR_EL1', ASM)
        self.assertIn('FPCR', ASM)
        self.assertIn('Lfjcvtzs_load_failed:', ASM)
        self.assertRegex(ASM, r"ldtr\s+w2, \[x1\]")
        self.assertRegex(ASM, r"tbnz\s+x3, #21, Lfjcvtzs_full")
        self.assertRegex(ASM, r"mov\s+w0, #0x1e7e0000")
        sets = [list(map(int, fields.split(','))) for fields in re.findall(r'^\.irp \w+, (.*)$', ASM, re.M)]
        self.assertEqual(sets, [list(range(32)), [0, 8, 16, 24], list(range(4, 18)), list(range(19, 31))])
        self.assertRegex(ASM, r"str\s+x0, \[sp, #32\]")
        self.assertRegex(ASM, r"ldp\s+x0, x1, \[sp\], #48")

    @unittest.skipUnless(platform.system() == 'Darwin' and platform.machine() == 'arm64',
                         'requires a Darwin arm64 assembler and FPSR')
    def test_native_jscvt(self):
        # Only replace the EL1 entry/return and platform-reserved x18. The
        # conversion, exceptional cases and saved FPSR are the kernel's code.
        def block(first, last):
            return ASM.split(first + ":", 1)[1].split(last + ":", 1)[0]
        body = block("Lfjcvtzs_convert", "Lfjcvtzs_finish") + """
Lfjcvtzs_finish:
    mov w0, w0
    orr x0, x0, x18, lsl #32
    ret
Lfjcvtzs_below_one:
""" + block("Lfjcvtzs_below_one", "Lfjcvtzs_load_failed")
        with tempfile.TemporaryDirectory() as temp:
            base = Path(temp)
            code = base / 'compare.s'
            code.write_text("""
.text
.global _native
_native:
    fmov d0, x0
    fjcvtzs w0, d0
    cset w1, eq
    orr x0, x0, x1, lsl #32
    ret
.global _fast
_fast:
    mrs x3, FPSR
    fmov d0, x0
    fcvtzs x0, d0
    fmov x1, d0
""" + body.replace("x18", "x8").replace("w18", "w8") + """
Lfjcvtzs_restore_fpsr:
    msr FPSR, x3
    mov x0, #-1
    ret
""")
            # A Gaokun3 running the target OS is also Darwin arm64. Its
            # trapped instruction is not an independent hardware reference.
            # Only an explicit feature=0 selects the integer comparison.
            feature = subprocess.run(['/usr/sbin/sysctl', '-n', 'hw.optional.arm.FEAT_JSCVT'],
                                     text=True, capture_output=True)
            flags = ['-DNO_JSCVT'] if feature.returncode == 0 and feature.stdout.strip() == '0' else []
            exe = base / 'compare'
            subprocess.run(['xcrun','clang','-Wall','-Werror','-O2',*flags,code,'-x','c','-','-o',exe],
                           text=True, input=HARNESS, check=True)
            subprocess.run([exe], check=True)


HARNESS = r"""
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
uint64_t fast(uint64_t);
#ifdef NO_JSCVT
#define COMPARISON "integer"
// ARM FPToFixedJS for the non-fallback inputs below. Decode binary64
// directly so the reference cannot itself trap or change the host FPSR.
static uint64_t reference(uint64_t bits, uint64_t *status) {
    const unsigned sign = bits >> 63;
    const int e = (int)((bits >> 52) & 2047) - 1023;
    if ((bits << 1) == 0) return (uint64_t)!sign << 32;
    if (e >= 63) { // NaNs can reach the fast result. Infinities fall back.
        *status |= 1;
        return 0;
    }
    const uint64_t sig = (bits & ((1ULL << 52) - 1)) | (1ULL << 52);
    const uint64_t mag = e < 0 ? 0 : e < 52 ? sig >> (52 - e) : sig << (e - 52);
    const int fraction = e < 0 || (e < 52 && (mag << (52 - e)) != sig);
    const int overflow = mag > 0x7fffffffULL + sign;
    *status |= overflow ? 1 : fraction ? 0x10 : 0;
    return (uint32_t)(sign ? -mag : mag) | ((uint64_t)!(fraction || overflow) << 32);
}
#else
#define COMPARISON "native"
uint64_t native(uint64_t);
#endif
static unsigned hits, fallbacks;
static uint64_t fpsr(void) {
    uint64_t value;
    __asm__ volatile("mrs %0, FPSR" : "=r"(value));
    return value;
}
static void set(uint64_t value) { __asm__ volatile("msr FPSR, %0" :: "r"(value)); }
static void check(uint64_t bits, uint64_t start) {
    set(start);
    uint64_t v = fast(bits), flags = fpsr();
    if (v == UINT64_MAX) {
        assert(flags == start);
        assert((bits >> 52 & 2047) == 0 || (bits >> 52 & 2047) >= 1086);
        ++fallbacks;
        return;
    }
#ifdef NO_JSCVT
    uint64_t expected = start;
    uint64_t ref = reference(bits, &expected);
#else
    set(start);
    uint64_t ref = native(bits), expected = fpsr();
#endif
    if (v != ref || flags != expected) {
        fprintf(stderr, "input %llx value %llx/%llx flags %llx/%llx\n",bits,v,ref,flags,expected);
        assert(0);
    }
    ++hits;
}
int main(void) {
    uint64_t saved = fpsr();
    for (unsigned e = 0; e < 2048; ++e) {
        uint64_t x = (uint64_t)e << 52;
        for (unsigned s = 0; s < 2; ++s) {
            uint64_t base = x | ((uint64_t)s << 63);
            for (int i = -4; i <= 4; ++i) check(base + i, 0);
            for (int i = 0; i < 52; ++i) check(base | (1ULL << i), i % 2 ? 0x10 : 0);
        }
    }
    set(saved);
    assert(hits && fallbacks);
    printf("PASS FJCVTZS: %u " COMPARISON " comparisons and %u clean fallbacks\n", hits, fallbacks);
}
"""
