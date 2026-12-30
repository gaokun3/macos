"""Run the PDC logic against a RAM register bank."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest


class PdcPin(unittest.TestCase):
    def test_enable_restore(self):
        root = Path(__file__).resolve().parents[1]
        source = (root / 'board/gaokun3/native/GaokunPonChannel.inc').read_text()
        begin = source.index('struct GaokunPdcPin')
        end = source.index('\n};', begin) + 3
        code = '#include <cstdint>\n#include <cassert>\n'
        code += source[begin:end].replace('__asm__ volatile("dsb sy" ::: "memory");', '(void)0;')
        code += """
int main(){
    uint32_t regs[1025]={};
    auto change=GaokunPdcPin::change;
    auto &enable=regs[4];
    enable=0xa5000001;
    assert(!change(nullptr,true));
    assert(!change(regs,true));
    regs[1024]=0x020400;
    assert(!change(regs,true));
    regs[0x114/4]=4;
    assert(!change(regs,false) && enable==0xa5000001);
    assert(change(regs,true) && enable==0xa5000003);
    assert(!change(regs,true) && enable==0xa5000003);
    enable|=0x10;
    assert(change(regs,false) && enable==0xa5000011);
    assert(!change(regs,false) && enable==0xa5000011);
    assert(regs[0x114/4]==4 && regs[1024]==0x020400);
}
"""
        with tempfile.TemporaryDirectory() as tmp:
            out = Path(tmp) / "pin"
            subprocess.run([os.environ.get('CXX', 'c++'), '-std=c++17', '-Wall',
                            '-Wextra', '-Werror', '-O2', '-x', 'c++', '-', '-o', out],
                           input=code, text=True, check=True)
            subprocess.run([out], check=True)


if __name__ == '__main__':
    unittest.main()
