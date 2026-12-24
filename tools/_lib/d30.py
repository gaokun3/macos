"""Check historical D30 metadata or import an existing, read-only copy of MAC27EFI. Local files only."""

import argparse
import hashlib
import json
import os
import shutil
import stat
import struct
import tempfile
import tomllib
import uuid
from datetime import datetime
from pathlib import Path

from paths import ROOT as R, runtime_dir

B = R / "board"
PROFILE = json.loads((B / "gaokun3.json").read_text())
_PREV = R / "evidence/previous.json"
LAST = json.loads(_PREV.read_text()) if _PREV.is_file() else {}
HASH = {
    name: h
    for h, name in (line.split() for line in (B / "D30-Screen.sha256").read_text().splitlines())
}
MENU = "EFI/UniXNU/unixnu.toml"
KERNEL = "EFI/UniXNU/Payloads/kernel-test.macho"


def require(x, why):
    if not x:
        raise ValueError(why)


def digest(file):
    with file.open("rb") as f:
        return hashlib.file_digest(f, "sha256").hexdigest()


def check():
    saved = B / "D30-Screen.toml"
    require(digest(saved) == HASH[MENU], "Screen menu changed")
    menu = tomllib.loads(saved.read_text())
    drivers = ["EFI/UniXNU/" + driver["path"] for driver in menu["driver"]]
    require(drivers == ["EFI/UniXNU/Drivers/Gaokun3SlBounce.efi",
                        "EFI/UniXNU/Drivers/DarwinBoot.efi"], "D30 driver order")
    require(
        set(HASH)
        == {
            "EFI/BOOT/BOOTAA64.EFI",
            *drivers,
            MENU,
            KERNEL,
            KERNEL + ".adt",
            KERNEL + ".trustcache",
            KERNEL + ".gpuaddon",
        },
        "wrong payload set",
    )
    if LAST:
        before = saved.read_bytes().replace(b' / Screen"', b'"')
        require(
            hashlib.sha256(before).hexdigest() == LAST["d30_before_screen"]["menu_sha256"],
            "D30 menu mismatch",
        )
    (item,) = menu["entry"]
    require(
        item["id"] == menu["boot"]["default"] and "EFI/UniXNU/" + item["path"] == KERNEL,
        "single boot entry",
    )
    mac = PROFILE["macos"]
    if LAST:
        require(
            sum(LAST["d30_screen"]["pages"].values()) * mac["page_bytes"] == mac["memory_bytes"],
            "page count",
        )
    require(
        len(mac["mpidrs"]) in (7, 8)
        and "cpus=7" in item["args"].split(),
        "CPU profile",
    )
    require(all(len(bytes.fromhex(h)) == 32 for h in HASH.values()), "bad file digest")
    print("PASS D30 and Screen menu SHA-256, single entry, 753664 pages. Metadata only.")


def capture(src):
    # Input is a path already mounted read-only by its owner or a local export.
    # The importer cannot select a device, mount, upload or write an EFI.
    dest = runtime_dir("backups")
    dest.mkdir(mode=0o700, parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=dest) as t:
        copy = Path(t) / "Screen"
        for name in [*HASH, "GK3LOG.BIN"]:
            path = src / name
            require(
                path.resolve().is_relative_to(src.resolve()) and stat.S_ISREG(path.lstat().st_mode),
                name,
            )
            require(0 < path.stat().st_size <= 256 * 1024**2, "invalid size " + name)
            target = copy / name
            target.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(path, target)
            if name in HASH:
                require(digest(target) == HASH[name], "unexpected payload " + name)
        log = copy / "GK3LOG.BIN"
        with log.open("rb") as stream:
            header = stream.read(32)
        info = PROFILE["efi"]
        expected = (
            b"GK3LOG01" + struct.pack("<II", 4096, 1024) + uuid.UUID(info["partuuid"]).bytes_le
        )
        require(
            log.stat().st_size == info["log_bytes"] and header == expected, "log header or size"
        )
        (copy / "SHA256SUMS").write_text(
            (B / "D30-Screen.sha256").read_text() + digest(log) + "  GK3LOG.BIN\n"
        )
        name = dest / datetime.now().strftime("D30-Screen-%Y%m%d-%H%M%S-%f")
        copy.rename(name)
        print(f"PASS {len(HASH)} matching files and a GK3 log, saved", name)


if __name__ == "__main__":
    os.umask(0o077)
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--import-copy", type=Path)
    args = ap.parse_args()
    check()
    if args.import_copy:
        capture(args.import_copy)
