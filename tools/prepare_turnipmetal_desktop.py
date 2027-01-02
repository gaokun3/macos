#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Prepare a separate source tree for a WindowServer trial. Never open a disk."""
import argparse
import os
from pathlib import Path
import shutil
import subprocess
import tempfile


ROOT = Path(__file__).resolve().parents[1]
SOURCE = ROOT / "gpu/turnipmetal"
BUNDLE = ROOT / ".build/turnipmetal/phase2/desktop/TurnipMetal.bundle"


def prepare(destination):
    if destination.is_symlink() or destination.exists():
        raise ValueError("a new, unused directory is required")
    destination = destination.resolve()
    # The test identity, scripts and driver must all be built from one revision.
    subprocess.run(["git", "diff", "--exit-code", "HEAD", "--", "gpu/turnipmetal",
                    "tools/build_turnipmetal.py", "tools/_lib/turnip_compiler.py",
                    "tools/_lib/desktop_addon.py", "tools/_lib/device_package.py",
                    "gpu/native/GaokunDesktop.cpp"], cwd=ROOT, check=True)
    subprocess.run(["codesign", "--verify", "--strict", "--deep", BUNDLE], check=True)
    destination.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=destination.parent) as td:
        tree = Path(td) / "tree"
        tree.mkdir()
        with subprocess.Popen(["git", "archive", "HEAD"], cwd=ROOT, stdout=subprocess.PIPE) as archive:
            subprocess.run(["tar", "-xf", "-", "-C", tree], stdin=archive.stdout, check=True)
            if archive.wait():
                raise RuntimeError("cannot archive source")
        for name in ("display.patch", "package.patch"):
            with (tree / "gpu/turnipmetal" / name).open("rb") as patch:
                subprocess.run(["patch", "--batch", "--forward", "-F", "0", "-p1"],
                               cwd=tree, stdin=patch, check=True)
        target = tree / ".build/tm-stage" / BUNDLE.name
        shutil.copytree(BUNDLE, target)
        subprocess.run(["codesign", "--verify", "--strict", "--deep", target], check=True)
        if destination.exists() or destination.is_symlink():
            raise FileExistsError(destination)
        os.rename(tree, destination)
    print(f"Prepared WindowServer source at {destination}. Stage the normal 26C91 inputs before building.")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path)
    prepare(parser.parse_args().output)
