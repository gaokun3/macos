"""Pair the APFS upload with its EFI job. Do not copy APFS to the EFI runner."""
from __future__ import annotations

import hashlib
import json
import os
from pathlib import Path
import re
import subprocess
import sys

MANIFEST = "Shared.raw.zst.sha256"
PART = "Shared.raw.zst.part-"


def digest(data):
    return hashlib.sha256(data).hexdigest()


def receipt(directory):
    parts = sorted(directory.glob(PART + "*"))
    if not parts or any(not re.fullmatch(r"[a-z]{2}", p.name[len(PART):])
                        or not p.stat().st_size for p in parts):
        raise ValueError("missing or invalid APFS parts")
    manifest = (directory / MANIFEST).read_bytes()
    names = [line.split(maxsplit=1)[1] for line in manifest.decode().splitlines()]
    if names != ["Shared.raw.zst", *(p.name for p in parts)]:
        raise ValueError("split file list differs from APFS manifest")
    return {"sha256": digest(manifest), "sizes": {p.name: p.stat().st_size for p in parts}}


def verify(remote, expected, release=None):
    """Check the remote again after the potentially long kernel build."""
    entries = json.loads(subprocess.check_output(["rclone", "lsjson", remote, "--files-only"]))
    files = {item["Name"]: item["Size"] for item in entries}
    if len(files) != len(entries) or "READY" in files:
        raise ValueError("duplicate names or already published run; start a new full build")
    parts = {name: size for name, size in files.items() if name.startswith(PART)}
    if not parts or parts != expected["sizes"] or "Shared.raw.zst" in files:
        raise ValueError("missing, extra or resized APFS parts; rerun the full build")
    manifest = subprocess.check_output(["rclone", "cat", remote + "/" + MANIFEST])
    if digest(manifest) != expected["sha256"]:
        raise ValueError("remote APFS manifest changed; rerun the full build")
    if release is None:
        return
    sums = (release / "SHA256SUMS").read_bytes()
    if subprocess.check_output(["rclone", "cat", remote + "/SHA256SUMS"]) != sums:
        raise ValueError("remote EFI manifest changed")
    for path in release.iterdir():
        if files.get(path.name) != path.stat().st_size:
            raise ValueError(f"missing or resized EFI file: {path.name}")
    # A normal checksum file. BUILD-INFO.txt in SHA256SUMS binds run and commit.
    ready = f"{digest(sums)}  SHA256SUMS\n{digest(manifest)}  {MANIFEST}\n".encode()
    subprocess.run(["rclone", "rcat", remote + "/READY"], input=ready, check=True)
    if subprocess.check_output(["rclone", "cat", remote + "/READY"]) != ready:
        raise ValueError("READY readback mismatch")


if __name__ == "__main__":
    if sys.argv[1] == "receipt":
        print(json.dumps(receipt(Path(sys.argv[2])), separators=(",", ":")))
    elif sys.argv[1] in ("check", "publish"):
        verify(sys.argv[2], json.loads(os.environ["APFS_RECEIPT"]),
               Path(sys.argv[3]) if sys.argv[1] == "publish" else None)
    else:
        sys.exit("expected receipt, check or publish")
