#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Local-only helper to stage SC8280XP CDSP Hexagon v68 userland runtime files
from the machine's read-only Windows DriverStore partition into
/private/var/db/gaokun-cdsp/ (strictly NEVER committed to Git).

Validates every staged file as a regular ELF32 little-endian EM_HEXAGON ET_DYN
shared object (e_flags == 0x68 on SC8280XP) with bounded size, and installs
atomically with 0644 permissions.
"""
from __future__ import annotations

import argparse
from hashlib import sha256
import os
from pathlib import Path
import struct
import sys
import tempfile

DEFAULT_DEST = Path("/private/var/db/gaokun-cdsp")
DRIVERSTORE_ROOT = Path("/Volumes/Windows/Windows/System32/DriverStore/FileRepository")
DRIVERSTORE_GLOB = "qcsubsys_ext_cdsp8280.inf_arm64_*"

REQUIRED_FILES = (
    "fastrpc_shell_unsigned_3",
)
OPTIONAL_FILES = (
    "libc++.so.1",
    "libc++abi.so.1",
    "example_image.so",
    "libloadalgo_skel.so",
)

MAX_SHELL_BYTES = 2 * 1024 * 1024   # INIT_FILELEN_MAX (2 MiB)
MAX_LIB_BYTES = 16 * 1024 * 1024    # 16 MiB cap for userland .so libraries
HEXAGON_MACHINE = 0xA4
HEXAGON_V68_FLAGS = 0x68


def inspect_hexagon_elf(path: Path, max_bytes: int) -> dict[str, int | str]:
    """Validate a regular file (never following symlinks) as ELF32 EM_HEXAGON ET_DYN."""
    if path.is_symlink() or not path.is_file():
        raise ValueError(f"not a regular file (symlinks forbidden): {path}")
    size = path.stat().st_size
    if size < 52 or size > max_bytes:
        raise ValueError(f"file size {size} outside [52, {max_bytes}]: {path}")
    data = path.read_bytes()
    if data[:4] != b"\x7fELF" or data[4] != 1 or data[5] != 1 or data[6] != 1:
        raise ValueError(f"not little-endian ELF32 v1: {path}")
    e_type, e_machine, e_version, _, _, _, e_flags, e_ehsize = struct.unpack_from(
        "<HHIIIIII", data, 16
    )[:8]
    # e_ehsize is at offset 40 (uint16)
    (e_ehsize,) = struct.unpack_from("<H", data, 40)
    if e_type != 3 or e_machine != HEXAGON_MACHINE or e_version != 1 or e_ehsize != 52:
        raise ValueError(
            f"unexpected ELF header (type={e_type} machine={e_machine:#x}): {path}"
        )
    return {
        "name": path.name,
        "bytes": len(data),
        "flags": e_flags,
        "sha256": sha256(data).hexdigest(),
    }


def discover_cdsp_source(driverstore: Path = DRIVERSTORE_ROOT) -> Path:
    """Locate qcsubsys_ext_cdsp8280.inf_arm64_*/CDSP on the read-only Windows volume."""
    if not driverstore.is_dir():
        raise FileNotFoundError(f"DriverStore directory not mounted: {driverstore}")
    matches = sorted(p / "CDSP" for p in driverstore.glob(DRIVERSTORE_GLOB) if (p / "CDSP").is_dir())
    if not matches:
        raise FileNotFoundError(f"No {DRIVERSTORE_GLOB}/CDSP found under {driverstore}")
    return matches[-1]


def atomic_copy(src: Path, dst: Path, mode: int = 0o644) -> None:
    dst.parent.mkdir(parents=True, exist_ok=True)
    data = src.read_bytes()
    fd, tmp_name = tempfile.mkstemp(prefix=".stage-", dir=dst.parent)
    tmp_path = Path(tmp_name)
    try:
        with os.fdopen(fd, "wb") as f:
            f.write(data)
            f.flush()
            os.fsync(f.fileno())
        os.chmod(tmp_path, mode)
        tmp_path.replace(dst)
    except Exception:
        tmp_path.unlink(missing_ok=True)
        raise


def stage_runtime(
    source_dir: Path,
    dest_dir: Path,
    *,
    extra_skels: tuple[Path, ...] = (),
    dry_run: bool = False,
    require_v68: bool = True,
) -> list[dict[str, int | str]]:
    if not source_dir.is_dir():
        raise FileNotFoundError(f"source CDSP directory missing: {source_dir}")

    planned: list[tuple[Path, dict[str, int | str]]] = []
    for name in REQUIRED_FILES:
        p = source_dir / name
        if not p.exists():
            raise FileNotFoundError(f"missing required CDSP runtime binary: {p}")
        info = inspect_hexagon_elf(p, MAX_SHELL_BYTES)
        if require_v68 and info["flags"] != HEXAGON_V68_FLAGS:
            raise ValueError(f"expected Hexagon v68 flags=0x68 for {p}, got {info['flags']:#x}")
        planned.append((p, info))

    for name in OPTIONAL_FILES:
        p = source_dir / name
        if not p.exists():
            continue
        info = inspect_hexagon_elf(p, MAX_LIB_BYTES)
        planned.append((p, info))

    for skel in extra_skels:
        if not skel.exists():
            raise FileNotFoundError(f"missing extra skel: {skel}")
        info = inspect_hexagon_elf(skel, MAX_LIB_BYTES)
        if require_v68 and info["flags"] != HEXAGON_V68_FLAGS:
            raise ValueError(f"expected Hexagon v68 flags=0x68 for {skel}, got {info['flags']:#x}")
        planned.append((skel, info))

    if not dry_run:
        dest_dir.mkdir(parents=True, exist_ok=True)
        os.chmod(dest_dir, 0o755)
        for src, _ in planned:
            atomic_copy(src, dest_dir / src.name, mode=0o644)

    return [info for _, info in planned]


def verify_staged(dest_dir: Path, *, require_v68: bool = True) -> list[dict[str, int | str]]:
    if not dest_dir.is_dir():
        raise FileNotFoundError(f"staged directory missing: {dest_dir}")
    results: list[dict[str, int | str]] = []
    for name in REQUIRED_FILES:
        p = dest_dir / name
        info = inspect_hexagon_elf(p, MAX_SHELL_BYTES)
        if require_v68 and info["flags"] != HEXAGON_V68_FLAGS:
            raise ValueError(f"expected Hexagon v68 flags=0x68 for {p}, got {info['flags']:#x}")
        results.append(info)
    for p in sorted(dest_dir.iterdir()):
        if p.name in REQUIRED_FILES or p.name.startswith("."):
            continue
        results.append(inspect_hexagon_elf(p, MAX_LIB_BYTES))
    return results


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--source-dir", type=Path, default=None,
                    help="explicit CDSP runtime directory (default: auto-discover on /Volumes/Windows)")
    ap.add_argument("--dest-dir", type=Path, default=DEFAULT_DEST,
                    help=f"destination sandbox directory (default: {DEFAULT_DEST})")
    ap.add_argument("--extra-skel", type=Path, action="append", default=[],
                    help="optional extra Hexagon v68 .so skel (e.g. libgaokun_htp_v68_skel.so) to stage")
    ap.add_argument("--dry-run", action="store_true",
                    help="validate source binaries without writing to dest-dir")
    ap.add_argument("--verify", action="store_true",
                    help="verify already-staged files in dest-dir")
    args = ap.parse_args()

    if args.verify:
        items = verify_staged(args.dest_dir)
    else:
        src = args.source_dir if args.source_dir is not None else discover_cdsp_source()
        items = stage_runtime(src, args.dest_dir, extra_skels=tuple(args.extra_skel), dry_run=args.dry_run)

    mode = "VERIFIED" if args.verify else ("DRY-RUN" if args.dry_run else "STAGED")
    for item in items:
        print(
            f"[{mode}] {item['name']:28s} {item['bytes']:10d} B  "
            f"flags={item['flags']:#04x}  sha256={item['sha256']}"
        )
    return 0


if __name__ == "__main__":
    sys.exit(main())
