#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build the pinned Mesa compiler archives needed by make plugin and make kernel.

Uses the upstream UniXNU bootstrap helpers on its own pinned checkout:
  * arm64e Mesa compiler archives -> .build/upstream/UniXNU-latest/build/mesa-tu-macos27
  * host Mesa compiler archives    -> .build/upstream/UniXNU-latest/build/mesa-tu
  * pinned Mesa source             -> .build/upstream/UniXNU-latest/.cache/mesa-work
and exposes them at the paths expected by the gaokun3 tools via .build symlinks.
The upstream helper downloads the pinned Mesa commit and patched sources declared by
UniXNU-latest (network required on first run; Meson/ninja and Python packages are
installed into an isolated venv under .build/upstream/UniXNU-latest/.cache).
"""

from __future__ import annotations

import importlib.util
import os
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(Path(__file__).resolve().parent))
from paths import upstream_root  # noqa: E402


def cap(cmd):
    return subprocess.check_output(cmd, text=True).strip()


def link(path: Path, target: Path) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    if path.is_symlink() or path.exists():
        if path.resolve() == target.resolve():
            return
        raise SystemExit(f"[mesa] {path} exists and is not a link to {target}")
    path.symlink_to(os.path.relpath(target, path.parent), target_is_directory=True)


def main() -> None:
    up = upstream_root() / "UniXNU-latest"
    script = up / "scripts/build-native-metal-plugin.py"
    if not script.is_file():
        raise SystemExit("[mesa] run `make fetch` first")
    spec = importlib.util.spec_from_file_location("upstream_bnmp", str(script))
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    mesa_src = up / ".cache/mesa-work"
    mesa_arm64e = up / "build/mesa-tu-macos27"
    mesa_host = up / "build/mesa-tu"
    print("[mesa] building arm64e compiler archives (upstream pinned Mesa)", flush=True)
    mod.ensure_mesa_compiler_archives(mesa_arm64e, mesa_src, target="macos27")
    sdk = cap(["xcrun", "--sdk", "macosx", "--show-sdk-path"])
    tools = {"clang": cap(["xcrun", "--sdk", "macosx", "--find", "clang"]),
             "clang++": cap(["xcrun", "--sdk", "macosx", "--find", "clang++"]), "sdk": sdk}
    print("[mesa] building host compiler archives", flush=True)
    mod.ensure_host_mesa_compiler_archives(mesa_host, mesa_src, tools)
    b = ROOT / ".build"
    link(b / ".cache/mesa-work", mesa_src)
    link(b / "build/mesa-tu-macos27", mesa_arm64e)
    link(b / "build/mesa-tu", mesa_host)
    print("[mesa] PASS: archives exposed at .build/build/mesa-tu and .build/build/mesa-tu-macos27", flush=True)


if __name__ == "__main__":
    main()
