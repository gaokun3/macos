#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Verify the two local gaokun3-firmware files. Optionally stage into an existing Data root."""
import argparse
import hashlib
import os
from pathlib import Path
import tempfile
import zlib

FILES = {
    "fingerpr.mbn": (3669575, "b081543c7b6ae4360969007836747601e8c48ec48a8335a5479e45ec0e34355a"),
    "gaokun3-goodix-cfg.bin": (224, "273537378e759cc19b829c6c5a3b5226da603b55f96be6bcdf9a2e66c6c26725"),
}


def verify(source):
    checked = {}
    for name, (size, digest) in FILES.items():
        path = source / name
        if path.stat().st_size != size:
            raise ValueError(f"wrong length: {path}")
        data = path.read_bytes()
        if hashlib.sha256(data).hexdigest() != digest:
            raise ValueError(f"SHA-256 mismatch: {path}")
        if name.endswith(".bin") and zlib.crc32(data) != 0x7aa2ecf5:
            raise ValueError(f"wrong Goodix type 14 template: {path}")
        checked[name] = data
        print(f"{digest}  {name} ({size})")
    return checked


def stage(root, checked):
    root = root.resolve(strict=True)
    dest = root / "private/var/ngpu/fingerprint"
    if dest.resolve() != dest:
        raise ValueError(f"refusing symlink in {dest}")
    dest.mkdir(mode=0o700, parents=True, exist_ok=True)
    for name, data in checked.items():
        with tempfile.NamedTemporaryFile(dir=dest, delete=False) as tmp:
            path = Path(tmp.name)
            tmp.write(data)
        try:
            os.replace(path, dest / name)
        finally:
            path.unlink(missing_ok=True)
    print(f"Staged in {dest}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source", type=Path, help="gaokun3-firmware/firmware")
    parser.add_argument("--data-root", type=Path, help="mounted Data volume or / on target (default verify only)")
    args = parser.parse_args()
    files = verify(args.source)
    if args.data_root:
        stage(args.data_root, files)
