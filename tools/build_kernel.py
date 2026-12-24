#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build the Gaokun3 macOS 27.3 (26C62) kernel, Wi-Fi core, and bootable p5 package.

Usage:
    python3 tools/build_kernel.py              # build ath11k core + XNU kernel + boot package
    python3 tools/build_kernel.py --skip-wifi  # rebuild kernel and package without rebuilding ath11k
    python3 tools/build_kernel.py --package-only  # validate and package the current candidate only
"""

from __future__ import annotations

import argparse
import os
import subprocess
import sys
from pathlib import Path

_ROOT = Path(__file__).resolve().parents[1]
_LIB = Path(__file__).resolve().parent / "_lib"
sys.path.insert(0, str(_LIB))


def _run_lib(script: str, *args: str) -> None:
    env = dict(os.environ)
    pp = env.get("PYTHONPATH", "")
    env["PYTHONPATH"] = f"{_LIB}:{pp}" if pp else str(_LIB)
    env.setdefault("NATIVE_METAL_A690_DESKTOP", "1")
    subprocess.run([sys.executable, "-B", str(_LIB / script), *args], cwd=_ROOT, env=env, check=True)


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--skip-wifi", action="store_true", help="skip rebuilding the ath11k Wi-Fi core")
    ap.add_argument("--package-only", action="store_true", help="skip compiling and only validate/package the current candidate")
    ap.add_argument("--variant", default=None, help="optional kernel variant passed to _lib/device.py")
    args = ap.parse_args()

    if not args.package_only:
        if not args.skip_wifi:
            if not (_ROOT / ".build/wifi/Ath12kWifi").is_dir():
                _run_lib("wifi/ath11k.py", "--fetch")
            _run_lib("wifi/ath11k.py")
        dev_args = ["--variant", args.variant] if args.variant else []
        _run_lib("device.py", *dev_args)
    _run_lib("device_package.py")


if __name__ == "__main__":
    main()
