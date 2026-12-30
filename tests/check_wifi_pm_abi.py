# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Compare arm64e callback calls in an unstripped kernel with its MHI core."""
import argparse
from pathlib import Path
import re
import subprocess


def call_types(asm):
    lines = asm.splitlines()
    result = []
    for i, line in enumerate(lines):
        if not re.search(r"\bblr\w*\s+x\d+", line):
            continue
        call = re.search(r"\bblraa\s+x\d+,\s*(x\d+)\b", line)
        if not call or not i:
            raise ValueError(f"expected a typed indirect call at {line.strip()}")
        tag = re.search(rf"\bmov\s+{call[1]},\s*#(0x[0-9a-f]+|\d+)\b", lines[i-1])
        if not tag or not int(tag[1], 0):
            raise ValueError(f"review discriminator load at {line.strip()}")
        result.append(int(tag[1], 0))
    return result


def check(kernel):
    nm = subprocess.check_output(["llvm-nm", "-n", "--defined-only", kernel], text=True)
    symbols = {fields[2]: int(fields[0], 16) for line in nm.splitlines()
               if len(fields := line.split()) == 3 and fields[1] in "tTsS"}

    def calls(name):
        start = symbols[name]
        end = min(x for x in symbols.values() if x > start)
        return call_types(subprocess.check_output([
            "llvm-objdump", "-d", "--no-show-raw-insn", f"--start-address={start:#x}",
            f"--stop-address={end:#x}", kernel], text=True))

    for local, core, count in (
        ("_gaokun_reset_channel", "_mhi_update_channel_state", 2),
        ("_gaokun_ipcr_start", "_mhi_probe", 1),
    ):
        expected = calls(core)
        if len(expected) != count or calls(local) != expected:
            raise ValueError(f"check callback ABI for {local} against {core}")
        print(f"PASS {local} matches {core} ({count} callbacks)")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("kernel", type=Path)
    check(parser.parse_args().kernel)
