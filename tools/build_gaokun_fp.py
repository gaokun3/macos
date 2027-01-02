#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build the standalone root-only GDIX5125 diagnostic tool on macOS."""
from pathlib import Path
import subprocess

ROOT = Path(__file__).resolve().parents[1]
SOURCE = ROOT / "board/gaokun3/touchid"
OUT = ROOT / ".build/gaokun-fp"


def build():
    OUT.mkdir(exist_ok=True, parents=True)
    objects = []
    flags = ["-arch", "arm64e", "-mmacosx-version-min=26.0", "-O2", "-Wall", "-Wextra", "-Werror"]
    for name in ("gaokun3-matcher.c", "gaokun_templates.c", "gaokun_store.cpp", "gaokun_fp_bridge.cpp"):
        c = name.endswith(".c")
        obj = OUT / (name + ".o")
        subprocess.run(["xcrun", "clang" if c else "clang++", "-std=c11" if c else "-std=c++17",
                        *flags, "-c", SOURCE / name, "-o", obj], check=True)
        objects.append(obj)
    binary = OUT / "gaokun-fp"
    subprocess.run(["xcrun", "clang++", *flags, *objects, "-framework", "IOKit",
                    "-framework", "CoreFoundation", "-o", binary], check=True)
    subprocess.run(["codesign", "--force", "--sign", "-", binary], check=True)
    subprocess.run(["codesign", "--verify", "--strict", binary], check=True)
    print(binary)


if __name__ == "__main__":
    build()
