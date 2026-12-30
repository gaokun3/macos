"""Exercise the same reset-vector eligibility checks used by ArmCpu."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest


class ResetViewTest(unittest.TestCase):
    def test_boot_cpu(self):
        board = Path(__file__).resolve().parents[1] / "board/gaokun3"
        patch = (board / "patches/armcpu/nap.patch").read_text()
        added = "\n".join(line[1:] for line in patch.splitlines() if line.startswith("+"))
        start = added.index("struct GaokunResetView {")
        end = added.index("\n};", start) + 3
        code = """
#include <cassert>
#include <cstdint>
#include <initializer_list>
static char gaokunStart[4];
""" + added[start:end] + """
int main() {
    for (auto base : {0x90000000ULL, 0x130000000ULL}) {
        GaokunResetView good{};
        good.physical = base;
        good.size = 0x100000;
        good.vector = base + 0x8000;
        good.handler = good.start = good.vector + 0x200c;
        good.virtualBase = reinterpret_cast<uintptr_t>(gaokunStart) - 0xa00c;
        good.entries = good.table = base + 0x20000;
        good.data = good.slot = base + 0x30000;
        good.root = base + 0x40000;
        good.active = (0x55ULL << 48) | good.root | 1;
        good.irq = good.irqPage = base + 0x50000;
        good.exception = good.exceptionPage = base + 0x60000;
        assert(good.check() == 0x3ff);
        assert(good.contains(base+good.size-8,8));
        assert(!good.contains(base-1,8) && !good.contains(base+good.size-7,8));
        assert(!good.contains(UINT64_MAX-8,16) && !good.contains(base,0));
        for (unsigned bit=0;bit<10;++bit) {
            auto v=good;
            if (bit==0) v.affinity=0x100;
            if (bit==1) ++v.vector;
            if (bit==2) ++v.table;
            if (bit==3) v.slot=0;
            if (bit==4) v.handler-=12; // ordinary idle target
            if (bit==5) v.irqPage=0;
            if (bit==6) ++v.exception;
            if (bit==7) v.root=v.active=base+0x100000;
            if (bit==8) v.active^=0x4000;
            if (bit==9) v.virtualBase+=0x4000;
            assert(v.check()==(0x3ffu ^ (1u<<bit)));
        }
        good.irq=good.exception;
        assert(!(good.check() & 0x60));
    }
}
"""
        with tempfile.TemporaryDirectory() as tmp:
            out = Path(tmp) / "reset"
            subprocess.run([os.environ.get("CXX", "c++"), "-std=c++17", "-O2",
                            "-Wall", "-Wextra", "-Werror", "-x", "c++", "-",
                            "-o", out], input=code, text=True, check=True)
            subprocess.run([out], check=True)


if __name__ == "__main__":
    unittest.main()
