#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Fetch pinned public upstream repositories declared in pins/sources.lock.toml.

Usage:
    python3 tools/fetch.py              # clone/checkout all pinned upstreams into .build/{upstream,src}/
    python3 tools/fetch.py --dry-run    # list pinned repositories and commits without cloning
"""

from __future__ import annotations

import argparse
import subprocess
import sys
import tomllib
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent / "_lib"))

from paths import ROOT, SOURCES_LOCK, upstream_root

GIT = [
    "git",
    "--no-optional-locks",
    "-c",
    "core.hooksPath=/dev/null",
    "-c",
    "submodule.recurse=false",
]

# Local directory aliases expected by NativeMetal build scripts (relative to upstream_root()).
# Pinned repositories whose build scripts also read files from earlier commits
# (for example NativeMetal f99ddcd for the M7 panel-pacing stage). A shallow
# clone cannot resolve `git show <old-commit>:<path>`, so these are fetched
# with full history.
FULL_HISTORY = {"UniXNU/NativeMetal"}

LOCAL_NAMES = {
    "UniXNU/UniXNU": "UniXNU-latest",
    "UniXNU/NativeMetal": "NativeMetal-latest",
    "UniXNU/Adreno740": "Adreno740-latest",
    "UniXNU/AdrenoMetal": "AdrenoMetal-latest",
    "UniXNU/metal2vulkan": "metal2vulkan-latest",
    "UniXNU/GopFramebuffer": "GopFramebuffer-latest",
    "UniXNU/UniXNU-sheng": "UniXNU-sheng-latest",
    "gaokun3/linux": "gaokun3-linux",
}


def fetch_repo(dest: Path, url: str, commit: str | None, *, history: bool = False) -> None:
    if not dest.exists():
        dest.parent.mkdir(parents=True, exist_ok=True)
        depth = [] if history else ["--depth=1"]
        subprocess.run([*GIT, "clone", *depth, "--no-tags", url, str(dest)], check=True)
    if history and (dest / ".git/shallow").exists():
        subprocess.run([*GIT, "-C", str(dest), "fetch", "--unshallow", "--no-tags", url], check=True)
    if not commit:
        return
    has = subprocess.run(
        [*GIT, "-C", str(dest), "cat-file", "-e", f"{commit}^{{commit}}"],
        stderr=subprocess.DEVNULL,
    )
    if has.returncode != 0:
        subprocess.run(
            [*GIT, "-C", str(dest), "fetch", "--depth=1", "--no-tags", url, commit],
            check=True,
        )
    subprocess.run([*GIT, "-C", str(dest), "checkout", "--detach", commit], check=True)


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--dry-run", action="store_true", help="list pinned repositories without cloning")
    args = ap.parse_args()

    data = tomllib.loads(SOURCES_LOCK.read_text(encoding="utf-8"))
    base = upstream_root()
    src_base = ROOT / ".build/src"
    if args.dry_run:
        print("# NativeMetal / reference upstreams -> .build/upstream/")
    for name, entry in data["upstream"].items():
        url = entry["url"]
        commit = entry.get("commit")
        local_name = LOCAL_NAMES.get(name, name.split("/")[-1])
        dest = base / local_name
        if args.dry_run:
            print(f"{local_name:28s} {commit or 'HEAD':40s} {url}")
            continue
        print(f"[fetch] {name} -> {dest}")
        fetch_repo(dest, url, commit, history=name in FULL_HISTORY)

    kernel_src = data.get("kernel_src", {})
    if kernel_src:
        if args.dry_run:
            print("\n# Kernel / driver patch baseline -> .build/src/")
        for name, entry in kernel_src.items():
            url = entry["url"]
            commit = entry.get("commit")
            local_name = name.split("/")[-1]
            dest = src_base / local_name
            if args.dry_run:
                print(f"{local_name:28s} {commit or 'HEAD':40s} {url}")
                continue
            print(f"[fetch-src] {name} -> {dest}")
            fetch_repo(dest, url, commit)


if __name__ == "__main__":
    main()
