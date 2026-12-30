#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build the Gaokun3 macOS 27.3 (26C62) kernel, Wi-Fi core, and bootable p5 package.

Usage:
    python3 tools/build_kernel.py              # build ath11k core + XNU kernel + boot package
    python3 tools/build_kernel.py --skip-wifi  # rebuild kernel and package without rebuilding ath11k
    python3 tools/build_kernel.py --assertions # diagnostic DEVELOPMENT kernel with MACH_ASSERT/IOASSERT/PROC_REF_DEBUG enabled
    python3 tools/build_kernel.py --system-keychain  # see board/gaokun3/SYSTEM_KEYCHAIN.md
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
    ap.add_argument("--iris-vt",action="store_true",
                    help="compile the decoder host (gk-vfw=1 gk-vt=1 for automatic startup, see board/gaokun3/VIDEO.md)")
    ap.add_argument("--system-keychain", action="store_true",
                    help="build a separate 26C62 AKS development candidate without deploying it")
    ap.add_argument("--assertions", action="store_true",
                    help="keep XNU MACH_ASSERT, proc_ref_debug, and IOASSERT enabled (diagnostic DEVELOPMENT build)")
    ap.add_argument("--iris-arp-check",action="store_true",help="add a root-only one-shot memory ownership test")
    ap.add_argument("--iris-encode","--iris-avc",dest="iris_avc", action="store_true", help="enable the Gen1 H.264 and HEVC VideoToolbox encoders")
    args = ap.parse_args()
    bt_tty = os.environ.get("GK3_BT_TTY") == "1"
    if bt_tty and (args.package_only or args.variant not in (None, "stable")):
        ap.error("GK3_BT_TTY=1 requires a full stable board build")
    if args.iris_avc and (not args.iris_vt or args.iris_arp_check):
        ap.error("--iris-avc requires --iris-vt and excludes --iris-arp-check")
    if args.iris_arp_check and not args.iris_vt:
        ap.error("--iris-arp-check requires --iris-vt")
    if args.assertions and args.package_only:
        ap.error("--assertions requires building the kernel")
    if args.system_keychain and (args.package_only or args.variant not in (None, "stable")
                                 or os.environ.get("GK3_OS", "26C62") != "26C62"):
        ap.error("--system-keychain requires a full stable 26C62 build")
    if args.iris_vt and (args.package_only or args.variant not in (None,"stable")):
        ap.error("--iris-vt requires a full stable board build")

    if not args.package_only:
        if not args.skip_wifi:
            if not (_ROOT / ".build/wifi/Ath12kWifi").is_dir():
                _run_lib("wifi/ath11k.py", "--fetch")
            _run_lib("wifi/ath11k.py")
        dev_args = ["--variant", args.variant] if args.variant else []
        if args.iris_vt:
            dev_args.append("--iris-vt")
        if args.iris_avc:
            dev_args.append("--iris-avc")
        if args.iris_arp_check:
            dev_args.append("--iris-arp-check")
        if args.assertions:
            dev_args.append("--assertions")
        if args.system_keychain:
            dev_args.append("--system-keychain")
        _run_lib("device.py", *dev_args)
        if bt_tty or args.system_keychain or args.assertions:
            # device.build already validates and packages by digest. Running
            # package-only here would pick up the unrelated daily candidate.
            return
    _run_lib("device_package.py")


if __name__ == "__main__":
    main()
