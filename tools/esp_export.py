#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Assemble a generic, bootable p5 ESP directory from built artifacts.

Unlike the historical device_install.py update controls (which assume a
particular GPT partition layout and the original author's EFI binary hashes),
this exporter only writes a directory tree. Copy that tree to any FAT32 ESP
(p5 / MAC27EFI on gaokun3) with the tool of your choice.
"""

from __future__ import annotations

import argparse
import hashlib
import os
import shutil
import sys
import struct
import tomllib
import uuid
from pathlib import Path

_ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(Path(__file__).resolve().parent / "_lib"))

from paths import ROOT, runtime_dir  # noqa: E402
import device_package  # noqa: E402

BLS_ENTRY = "loader/entries/gaokun3-unixnu.conf"
BLS_DATA = b"title macOS 27.3 - UniXNU\nversion 26C62\nefi /EFI/BOOT/BOOTAA64.EFI\n"
LOG_BYTES = 4 * 1024 * 1024


def digest(path: Path) -> str:
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def require(value, why: str) -> None:
    if not value:
        raise SystemExit("[esp_export] " + why)


def copy_file(src: Path, dst: Path) -> None:
    require(src.is_file() and src.stat().st_size > 0, f"missing or empty input: {src}")
    dst.parent.mkdir(parents=True, exist_ok=True)
    shutil.copyfile(src, dst)


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--output", required=True, type=Path, help="new/empty directory to receive the ESP tree")
    ap.add_argument("--package", default=None, help="built kernel SHA-256 or candidate name (default: .build/native/candidate)")
    ap.add_argument("--loader", required=True, type=Path, help="upstream-built UniXNU.efi -> EFI/BOOT/BOOTAA64.EFI")
    ap.add_argument("--darwinboot", required=True, type=Path, help="upstream-built DarwinBoot.efi -> EFI/UniXNU/Drivers/DarwinBoot.efi")
    ap.add_argument("--slbounce", type=Path, default=ROOT / ".build/efi/slbounce/Gaokun3SlBounce.efi", help="make slbounce output")
    ap.add_argument("--tcblaunch", required=True, type=Path, help="legacy signed tcblaunch.exe (user supplied)")
    ap.add_argument("--boot-args", default="", help="optional full EXPANDED board flag set (e.g. gaokun-bl=1 ... gkh=8 gkl=1, or gk8=0 for 7-core); regenerates unixnu.toml with device_package.menu()")
    ap.add_argument("--esp-partuuid", default=None, help="PARTUUID of the target ESP (for the optional GK3LOG.BIN header)")
    args = ap.parse_args()

    out: Path = args.output.expanduser().resolve()
    require(not out.exists() or (out.is_dir() and not any(out.iterdir())),
            f"output must not exist or be empty: {out}")
    require(args.loader.is_file(), f"missing upstream UniXNU loader: {args.loader}")
    require(args.darwinboot.is_file(), f"missing upstream DarwinBoot: {args.darwinboot}")
    require(args.slbounce.is_file(), f"missing slbounce output: {args.slbounce}")
    require(args.tcblaunch.is_file(), f"missing legacy tcblaunch.exe: {args.tcblaunch}")

    name = args.package or (device_package.OUT / "candidate").read_text().strip()
    root, manifest = device_package.package(reference=name)
    toml_path = root / device_package.MENU
    cfg = tomllib.loads(toml_path.read_text())
    release = cfg["entry"][0]["title"].split(" - ")[1].split()[0]
    if args.boot_args:
        opts = device_package.options(args.boot_args)
        if opts.get(device_package.HANDOFF_RETRY) == "8":
            require(opts.get(device_package.LIVE_WAKE) == "1", "gkh=8 requires gkl=1 (M9 GMEM plugin)")
        body = device_package.menu(release, single=True, flags=args.boot_args)
        cfg = tomllib.loads(body.decode())
    require(len(cfg["entry"]) == 1, "unixnu.toml must contain exactly one boot entry")
    entry = cfg["entry"][0]
    require(entry["path"] == "Payloads/kernel-d31.macho", "unexpected kernel payload path")
    require([d["path"] for d in cfg["driver"]] ==
            ["Drivers/Gaokun3SlBounce.efi", "Drivers/DarwinBoot.efi"], "unexpected driver order")

    out.mkdir(parents=True, exist_ok=True)
    # 1. Validated kernel payloads and menu from make kernel / make package.
    for path in sorted(p for p in root.rglob("*") if p.is_file() and p.name != "sha256.json"):
        rel = path.relative_to(root)
        dst = out / rel
        dst.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(path, dst)
    if args.boot_args:
        (out / device_package.MENU).write_bytes(device_package.menu(release, single=True, flags=args.boot_args))
    # 2. Boot-time drivers: open-source slbounce plus the two upstream UniXNU outputs.
    copy_file(args.slbounce, out / "EFI/UniXNU/Drivers/Gaokun3SlBounce.efi")
    copy_file(args.darwinboot, out / "EFI/UniXNU/Drivers/DarwinBoot.efi")
    copy_file(args.loader, out / "EFI/BOOT/BOOTAA64.EFI")
    # 3. EL2 trampoline and the Visor menu entry that points at the same volume loader.
    copy_file(args.tcblaunch, out / "tcblaunch.exe")
    bls = out / BLS_ENTRY
    bls.parent.mkdir(parents=True, exist_ok=True)
    bls.write_bytes(BLS_DATA)
    # 4. Optional persistent plugin log, bound to the target ESP PARTUUID.
    if args.esp_partuuid:
        try:
            part = uuid.UUID(args.esp_partuuid)
        except ValueError:
            raise SystemExit("[esp_export] --esp-partuuid is not a UUID")
        header = b"GK3LOG01" + struct.pack("<II", 4096, 1024) + part.bytes_le
        with (out / "GK3LOG.BIN").open("wb") as log:
            log.write(header)
            log.truncate(LOG_BYTES)
    # 5. Manifest + self-check.
    lines = []
    for path in sorted(p for p in out.rglob("*") if p.is_file()):
        rel = path.relative_to(out).as_posix()
        h = digest(path)
        lines.append(f"{h}  {rel}")
    (out / "SHA256SUMS").write_text("\n".join(lines) + "\n")
    require(all((out / rel).is_file() for rel in (device_package.D31, device_package.MENU)), "package copy incomplete")
    print(f"[esp_export] wrote {out} ({len(lines)} files, {sum((out/p).stat().st_size for p in out.rglob("*") if p.is_file())} bytes)")
    print("[esp_export] copy the directory contents to the FAT32 ESP root (p5), then select the Visor entry \"macOS 27.3 - UniXNU\"")
    if not args.esp_partuuid:
        print("[esp_export] note: GK3LOG.BIN not generated (pass --esp-partuuid <your p5 PARTUUID> to create the 4 MiB log header)")


if __name__ == "__main__":
    main()
