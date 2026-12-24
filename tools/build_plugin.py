#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build the NativeMetal A690 GPU plugin (arm64e) from pinned upstream sources.

Usage:
    python3 tools/build_plugin.py                    # default M8b WindowServer build (--ws-tiles --ws-capture-fix)
    python3 tools/build_plugin.py --help             # show all plugin build options
"""

from __future__ import annotations

import shutil
import sys
import time
from pathlib import Path

_ROOT = Path(__file__).resolve().parents[1]
_LIB = Path(__file__).resolve().parent / "_lib"
sys.path.insert(0, str(_LIB))

import build_nm_a690_plugin as _impl


def _publish_latest(work: Path, target: Path) -> None:
    bundle = work / "NativeAdrenoMetal.bundle"
    receipt = work / "bundle-receipt.json"
    if not (bundle.is_dir() and receipt.is_file()):
        return
    dst_bundle = target / "NativeAdrenoMetal.bundle"
    if dst_bundle.exists():
        shutil.rmtree(dst_bundle)
    shutil.copytree(bundle, dst_bundle)
    shutil.copy2(receipt, target / "bundle-receipt.json")
    print(f"[build_plugin] Published latest bundle -> {target}")


def main() -> None:
    argv = sys.argv[1:]
    out_root = _ROOT / ".build/nm_a690_plugin"
    default_work: Path | None = None
    if not argv:
        default_work = out_root / f"m8b-{int(time.time())}"
        sys.argv = [sys.argv[0], "--ws-tiles", "--ws-capture-fix", "--work-dir", str(default_work)]
    _impl.main()
    if default_work is not None:
        _publish_latest(default_work, out_root)


if __name__ == "__main__":
    main()
