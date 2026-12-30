# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Compile the actual counter reader with the Darwin assembler, even on Linux."""
from pathlib import Path
import re
import subprocess as sp
import tempfile
import unittest


class DrainClock(unittest.TestCase):
    def test_counter_instruction(self):
        src = Path(__file__).resolve().parents[1] / "board/gaokun3/native/GaokunNvme.cpp"
        text = src.read_text().split("struct DrainClock {", 1)[1].split("void wait()", 1)[0]
        asm, = re.findall(r'__asm__ volatile\([^\n]+;', text)
        code = 'unsigned long long sample(void) { unsigned long long ticks;\n' + asm + '\nreturn ticks; }\n'
        with tempfile.TemporaryDirectory() as d:
            obj = Path(d) / "counter.o"
            sp.run(["clang", "-target", "arm64-apple-darwin", "-ffreestanding", "-O2",
                    "-x", "c", "-c", "-", "-o", obj], input=code, text=True, check=True)
            # Little-endian ISB followed by MRS Xn,CNTVCT_EL0. Ignore Rt.
            data = obj.read_bytes()
            i = data.index(bytes.fromhex("df3f03d5")) + 4
            insn = int.from_bytes(data[i:i + 4], "little")
            self.assertEqual(insn & ~31, 0xd53be040, "missing MRS CNTVCT_EL0")


if __name__ == "__main__":
    unittest.main()
