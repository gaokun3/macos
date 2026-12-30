#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Deterministic MAC27EFI FAT32 builder and NVMe ESP/GPT pre-flight verifier.

Satisfies every exact binary invariant checked by:
- board/gaokun3/native/GaokunNvmeGpt.h   (GPT CRCs, non-overlap, MAC27EFI + macOS slots)
- board/gaokun3/native/GaokunBootLog.h   (exact 1 GiB FAT32 BPB, LBA 6 backup, FAT1==FAT2,
                                          clean FAT[1], single-cluster root, contiguous 4 MiB GK3LOG.BIN)
- board/gaokun3/native/GaokunWifiFw.h    (serial 0x9865fa98, label MAC27EFI, WIFI_FW/*)

Uses only the Python 3 standard library so the exact same tool runs on macOS (build host)
and Fedora Linux (on the gaokun3 tablet during Phase 2 internal NVMe deployment).
"""

from __future__ import annotations

import argparse
import json
import math
import pathlib
import re
import struct
import sys
import tempfile
import tomllib
import uuid
import zlib
from dataclasses import dataclass

SECTOR_BYTES = 512
SEC_PER_CLUS = 8
CLUSTER_BYTES = SECTOR_BYTES * SEC_PER_CLUS  # 4096
RESERVED_SECS = 32
NUM_FATS = 2
TOTAL_SECS = 2_097_152  # 1 GiB exact (GaokunBootLog.h Log::espSize)
SECTORS_PER_FAT = 2048  # exact BPB requirement (word(36) == 2048)
DATA_START_LBA = RESERVED_SECS + NUM_FATS * SECTORS_PER_FAT  # 4128
ROOT_CLUSTER = 2
TOTAL_DATA_CLUSTERS = (TOTAL_SECS - DATA_START_LBA) // SEC_PER_CLUS  # 261,628
MAX_CLUSTER = ROOT_CLUSTER + TOTAL_DATA_CLUSTERS - 1  # 261,629
FAT_EOC = 0x0FFFFFFF

MAC27EFI_SERIAL = 0x9865FA98
MAC27EFI_LABEL = b"MAC27EFI   "
MAC27EFI_FSTYPE = b"FAT32   "
MAC27EFI_PART_TYPE = uuid.UUID("C12A7328-F81F-11D2-BA4B-00A0C93EC93B")
MAC27EFI_PART_GUID = uuid.UUID("2064B796-031C-422D-BAFC-A331E5832D5C")
APFS_PART_TYPE = uuid.UUID("7C3457EF-0000-11AA-AA11-00306543ECAC")

GK3LOG_NAME_83 = b"GK3LOG  BIN"
GK3LOG_CLUSTERS = 1024
GK3LOG_BYTES = GK3LOG_CLUSTERS * CLUSTER_BYTES  # 4 MiB exact
GK3LOG_MARKER = (
    b"GK3LOG01"
    + struct.pack("<II", CLUSTER_BYTES, GK3LOG_CLUSTERS)
    + MAC27EFI_PART_GUID.bytes_le
)

MENU = "EFI/UniXNU/unixnu.toml"
REQUIRED_ESP_PATHS = (
    "GK3LOG.BIN",
    "tcblaunch.exe",
    "EFI/BOOT/BOOTAA64.EFI",
    MENU,
    "EFI/UniXNU/Drivers/Gaokun3SlBounce.efi",
    "EFI/UniXNU/Drivers/DarwinBoot.efi",
)
WIFI_PATHS = (
    "WIFI_FW/amss.bin",
    "WIFI_FW/board-2.bin",
    "WIFI_FW/m3.bin",
    "WIFI_FW/regdb.bin",
)

VALID_SHORT_CHARS = set(b"ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789$%'-_@~`!(){}^#&")


def wifi_paths(flags: list[str]) -> tuple[str, ...]:
    """Match the runtime firmware lookup for one fully expanded menu entry."""
    if "gaokun-wifi=5" in flags or "gaokun-wifi=6" in flags:
        return WIFI_PATHS
    if "gaokun-wifi=4" in flags:
        return WIFI_PATHS[:1]
    return ()


def _menu_paths(menu: bytes) -> list[str]:
    """Check every advertised slot, including rollback entries. Read only the FAT image."""
    cfg = tomllib.loads(menu.decode("utf-8"))
    entries, boot = cfg.get("entry"), cfg.get("boot")
    if not isinstance(entries, list) or not entries or not isinstance(boot, dict):
        raise ValueError("Missing boot menu entries")
    ids: set[str] = set()
    paths: dict[str, str] = {}
    for entry in entries:
        if not isinstance(entry, dict):
            raise ValueError("Malformed boot entry")
        name, kernel, args = entry.get("id"), entry.get("path"), entry.get("args", "")
        if not isinstance(name, str) or not name or name in ids or not isinstance(args, str):
            raise ValueError("Invalid or duplicate boot entry")
        ids.add(name)
        if kernel == "Payloads/AdspTrial.efi" and entry.get("type") == "efi":
            tokens = args.split()
            if "gk-spk=1" not in tokens or any(f.startswith(("gk-adsp-pre=", "gk-slpi-pre=", "gk-nsp0-pre=")) for f in tokens):
                raise ValueError("Invalid speaker firmware handoff")
            paths["efi/unixnu/payloads/adsptrial.efi"] = "EFI/UniXNU/" + kernel
            kernel = "Payloads/kernel-rw2.macho"
        elif kernel == "Payloads/SlpiTrial.efi" and entry.get("type") == "efi":
            tokens = args.split()
            if any(f.startswith(("gk-slpi-pre=", "gk-adsp-pre=", "gk-nsp0-pre=", "gk-spk=", "gk-mic=")) for f in tokens):
                raise ValueError("Invalid SLPI firmware handoff")
            paths["efi/unixnu/payloads/slpitrial.efi"] = "EFI/UniXNU/" + kernel
            kernel = "Payloads/kernel-rw2.macho"
        elif kernel == "Payloads/Nsp0Trial.efi" and entry.get("type") == "efi":
            tokens = args.split()
            if any(f.startswith(("gk-nsp0-pre=", "gk-slpi-pre=", "gk-adsp-pre=", "gk-spk=", "gk-mic=")) for f in tokens):
                raise ValueError("Invalid NSP0 firmware handoff")
            paths["efi/unixnu/payloads/nsp0trial.efi"] = "EFI/UniXNU/" + kernel
            kernel = "Payloads/kernel-rw2.macho"
        if not isinstance(kernel, str) or not re.fullmatch(r"Payloads/kernel-[A-Za-z0-9_-]+\.macho", kernel):
            raise ValueError(f"Unexpected kernel path in {name}")
        flags = args.split()
        needed = ["EFI/UniXNU/" + kernel + ext for ext in ("", ".adt", ".vroot", ".trustcache")]
        if "gpu-addon=1" in flags:
            needed.append("EFI/UniXNU/" + kernel + ".gpuaddon")
        needed.extend(wifi_paths(flags))
        for rel in needed:
            paths.setdefault(rel.lower(), rel)
    if not isinstance(boot.get("default"), str) or boot["default"] not in ids:
        raise ValueError("Missing default boot entry")
    return list(paths.values())


def _short_checksum(name83: bytes) -> int:
    s = 0
    for b in name83:
        s = (((s & 1) << 7) + (s >> 1) + b) & 0xFF
    return s


def _is_valid_83_exact(name: str) -> bytes | None:
    if name in (".", "..") or name.startswith(".") or name.endswith("."):
        return None
    parts = name.split(".")
    if len(parts) > 2:
        return None
    stem = parts[0]
    ext = parts[1] if len(parts) == 2 else ""
    if not (1 <= len(stem) <= 8) or len(ext) > 3:
        return None
    try:
        sb = stem.encode("ascii")
        eb = ext.encode("ascii")
    except UnicodeEncodeError:
        return None
    if not all(c in VALID_SHORT_CHARS for c in sb + eb):
        return None
    return sb.ljust(8, b" ") + eb.ljust(3, b" ")


def _make_short_name(name: str, used: set[bytes]) -> tuple[bytes, bool]:
    exact = _is_valid_83_exact(name)
    if exact is not None and exact not in used:
        used.add(exact)
        return exact, False

    up = name.upper()
    if "." in up and not up.startswith("."):
        stem_raw, ext_raw = up.rsplit(".", 1)
    else:
        stem_raw, ext_raw = up, ""
    stem_clean = bytes(c for c in stem_raw.encode("ascii", "ignore") if c in VALID_SHORT_CHARS)
    ext_clean = bytes(c for c in ext_raw.encode("ascii", "ignore") if c in VALID_SHORT_CHARS)[:3]
    if not stem_clean:
        stem_clean = b"FILE"

    for idx in range(1, 999999):
        suffix = f"~{idx}".encode("ascii")
        prefix = stem_clean[: max(1, 8 - len(suffix))]
        cand = (prefix + suffix).ljust(8, b" ") + ext_clean.ljust(3, b" ")
        if cand not in used:
            used.add(cand)
            return cand, True
    raise RuntimeError(f"Could not generate unique 8.3 name for {name!r}")


def _encode_lfn_entries(name: str, name83: bytes) -> bytes:
    csum = _short_checksum(name83)
    code_units = list(struct.unpack(f"<{len(name)}H", name.encode("utf-16le")))
    chunks = [code_units[i : i + 13] for i in range(0, len(code_units), 13)]
    out = bytearray()
    for rev_idx in range(len(chunks) - 1, -1, -1):
        chunk = list(chunks[rev_idx])
        if len(chunk) < 13:
            chunk.append(0x0000)
            while len(chunk) < 13:
                chunk.append(0xFFFF)
        order = rev_idx + 1
        if rev_idx == len(chunks) - 1:
            order |= 0x40
        entry = bytearray(32)
        entry[0] = order
        entry[1:11] = struct.pack("<5H", *chunk[0:5])
        entry[11] = 0x0F
        entry[12] = 0x00
        entry[13] = csum
        entry[14:26] = struct.pack("<6H", *chunk[5:11])
        entry[26:28] = b"\x00\x00"
        entry[28:32] = struct.pack("<2H", *chunk[11:13])
        out.extend(entry)
    return bytes(out)


def _encode_short_entry(name83: bytes, attr: int, first_cluster: int, size: int) -> bytes:
    # Fixed deterministic timestamp: 2026-12-27 00:00:00
    dos_date = ((2026 - 1980) << 9) | (12 << 5) | 27
    dos_time = 0
    return struct.pack(
        "<11sBBBHHHHHHHL",
        name83,
        attr,
        0,
        0,
        dos_time,
        dos_date,
        dos_date,
        (first_cluster >> 16) & 0xFFFF,
        dos_time,
        dos_date,
        first_cluster & 0xFFFF,
        size,
    )


def _build_boot_sector() -> bytes:
    sec = bytearray(SECTOR_BYTES)
    sec[0:3] = b"\xEB\x58\x90"
    sec[3:11] = b"GAOKUN3 "
    struct.pack_into("<H", sec, 11, SECTOR_BYTES)
    sec[13] = SEC_PER_CLUS
    struct.pack_into("<H", sec, 14, RESERVED_SECS)
    sec[16] = NUM_FATS
    struct.pack_into("<H", sec, 17, 0)  # root_entries (FAT32 = 0)
    struct.pack_into("<H", sec, 19, 0)  # total16 (FAT32 = 0)
    sec[21] = 0xF8  # media descriptor
    struct.pack_into("<H", sec, 22, 0)  # fat_size16 (FAT32 = 0)
    struct.pack_into("<H", sec, 24, 63)  # sectors per track
    struct.pack_into("<H", sec, 26, 255)  # heads
    struct.pack_into("<I", sec, 28, 0)  # hidden sectors
    struct.pack_into("<I", sec, 32, TOTAL_SECS)
    struct.pack_into("<I", sec, 36, SECTORS_PER_FAT)
    struct.pack_into("<H", sec, 40, 0)  # ext flags
    struct.pack_into("<H", sec, 42, 0)  # fs version 0.0
    struct.pack_into("<I", sec, 44, ROOT_CLUSTER)
    struct.pack_into("<H", sec, 48, 1)  # FSInfo sector
    struct.pack_into("<H", sec, 50, 6)  # Backup boot sector
    sec[64] = 0x80  # drive number
    sec[66] = 0x29  # extended boot signature
    struct.pack_into("<I", sec, 67, MAC27EFI_SERIAL)
    sec[71:82] = MAC27EFI_LABEL
    sec[82:90] = MAC27EFI_FSTYPE
    sec[510] = 0x55
    sec[511] = 0xAA
    return bytes(sec)


def _build_fsinfo(free_clusters: int, next_free: int) -> bytes:
    sec = bytearray(SECTOR_BYTES)
    struct.pack_into("<I", sec, 0, 0x41615252)
    struct.pack_into("<I", sec, 484, 0x61417272)
    struct.pack_into("<I", sec, 488, free_clusters)
    struct.pack_into("<I", sec, 492, next_free)
    struct.pack_into("<I", sec, 508, 0xAA550000)
    return bytes(sec)


def build_mac27efi_image(esp_dir: pathlib.Path, out_path: pathlib.Path) -> None:
    esp_dir = esp_dir.resolve()
    if not esp_dir.is_dir():
        raise FileNotFoundError(f"ESP directory not found: {esp_dir}")
    if out_path.is_symlink() or (out_path.exists() and not out_path.is_file()):
        raise ValueError("Image output must be a regular file")
    if out_path.resolve().is_relative_to(esp_dir):
        raise ValueError("Keep image output outside the source ESP directory")
    out_path.parent.mkdir(parents=True, exist_ok=True)
    # Keep an existing image intact if a copy, allocation or final check fails.
    with tempfile.TemporaryDirectory(dir=out_path.parent) as tmp:
        image = pathlib.Path(tmp) / "mac27efi.img"
        used_clusters, free_clusters = _write_image(esp_dir, image)
        verify_esp_stream(image)
        image.replace(out_path)
    print(
        f"Built & verified {out_path} ({TOTAL_SECS * SECTOR_BYTES:,} B, "
        f"used={used_clusters} clusters / {used_clusters * CLUSTER_BYTES / (1024*1024):.1f} MiB, "
        f"free={free_clusters} clusters)"
    )


def _write_image(esp_dir: pathlib.Path, out_path: pathlib.Path) -> tuple[int, int]:

    # Collect directory tree, ignoring hidden dotfiles (like .DS_Store)
    def collect_children(d: pathlib.Path) -> list[pathlib.Path]:
        items = [p for p in d.iterdir() if not p.name.startswith(".")]
        if any(p.is_symlink() or not (p.is_file() or p.is_dir()) for p in items):
            raise ValueError(f"Unexpected symlink or special file under {d}")
        if len({p.name.casefold() for p in items}) != len(items):
            raise ValueError(f"Duplicate FAT names under {d}")
        # Place GK3LOG.BIN first in root so it always occupies clusters 3..1026
        items.sort(key=lambda p: (0 if (d == esp_dir and p.name.upper() == "GK3LOG.BIN") else 1, p.name))
        return items

    fat = [0] * (SECTORS_PER_FAT * SECTOR_BYTES // 4)
    fat[0] = 0x0FFFFFF8
    fat[1] = 0x0FFFFFFF  # clean shutdown + no hard error
    fat[ROOT_CLUSTER] = FAT_EOC

    next_cluster = ROOT_CLUSTER + 1
    cluster_writes: list[tuple[int, bytes]] = []
    files: list[tuple[int, pathlib.Path, int]] = []

    def alloc_chain(count: int) -> int:
        nonlocal next_cluster
        if count <= 0:
            return 0
        start = next_cluster
        if start + count - 1 > MAX_CLUSTER:
            raise RuntimeError("MAC27EFI 1 GiB image out of space")
        for c in range(start, start + count - 1):
            fat[c] = c + 1
        fat[start + count - 1] = FAT_EOC
        next_cluster += count
        return start

    def build_dir(d: pathlib.Path, this_cluster: int, parent_cluster: int) -> None:
        buf = bytearray()
        used_83: set[bytes] = set()
        if this_cluster == ROOT_CLUSTER:
            buf.extend(_encode_short_entry(MAC27EFI_LABEL, 0x08, 0, 0))
        else:
            buf.extend(_encode_short_entry(b".          ", 0x10, this_cluster, 0))
            buf.extend(_encode_short_entry(b"..         ", 0x10, 0 if parent_cluster == ROOT_CLUSTER else parent_cluster, 0))

        children = collect_children(d)
        # Ensure GK3LOG.BIN is always present in root with exact 4 MiB + valid marker
        if this_cluster == ROOT_CLUSTER:
            gk3_entries = [p for p in children if p.is_file() and p.name.upper() == "GK3LOG.BIN"]
            if len(gk3_entries) != 1:
                raise ValueError("Root directory must contain exactly one GK3LOG.BIN")

        for child in children:
            name83, need_lfn = _make_short_name(child.name, used_83)
            if child.is_dir():
                attr, size = 0x10, 0
                start = alloc_chain(1)
                build_dir(child, start, this_cluster)
            else:
                attr, size = 0x20, child.stat().st_size
                if this_cluster == ROOT_CLUSTER and child.name.upper() == "GK3LOG.BIN":
                    if size != GK3LOG_BYTES:
                        raise ValueError(f"GK3LOG.BIN size is {size}, expected {GK3LOG_BYTES}")
                    with child.open("rb") as source:
                        if source.read(32) != GK3LOG_MARKER:
                            raise ValueError(
                                "GK3LOG.BIN 32-byte GK3LOG01/PARTUUID marker mismatch. "
                                "This image profile requires the MAC27EFI partition in GaokunBootLog.h"
                            )
                start = alloc_chain(math.ceil(size / CLUSTER_BYTES))
                if size:
                    files.append((start, child, size))
            if need_lfn:
                buf.extend(_encode_lfn_entries(child.name, name83))
            buf.extend(_encode_short_entry(name83, attr, start, size))

        cluster_writes.append((this_cluster, bytes(buf[:CLUSTER_BYTES])))
        if len(buf) > CLUSTER_BYTES:
            if this_cluster == ROOT_CLUSTER:
                raise ValueError("GaokunBootLog requires a single-cluster root directory")
            tail = bytes(buf[CLUSTER_BYTES:])
            extra = alloc_chain(math.ceil(len(tail) / CLUSTER_BYTES))
            fat[this_cluster] = extra
            cluster_writes.append((extra, tail))

    build_dir(esp_dir, ROOT_CLUSTER, ROOT_CLUSTER)

    used_clusters = next_cluster - ROOT_CLUSTER
    free_clusters = TOTAL_DATA_CLUSTERS - used_clusters
    boot_sec = _build_boot_sector()
    fsinfo_sec = _build_fsinfo(free_clusters, next_cluster)
    fat_bytes = struct.pack(f"<{len(fat)}I", *fat)

    with out_path.open("wb") as f:
        f.truncate(TOTAL_SECS * SECTOR_BYTES)
        # Primary boot + FSInfo
        f.seek(0)
        f.write(boot_sec)
        f.seek(1 * SECTOR_BYTES)
        f.write(fsinfo_sec)
        # Backup boot + FSInfo (GaokunNvme.h:97 requires LBA 6 == LBA 0)
        f.seek(6 * SECTOR_BYTES)
        f.write(boot_sec)
        f.seek(7 * SECTOR_BYTES)
        f.write(fsinfo_sec)
        # FAT1 and FAT2
        f.seek(RESERVED_SECS * SECTOR_BYTES)
        f.write(fat_bytes)
        f.seek((RESERVED_SECS + SECTORS_PER_FAT) * SECTOR_BYTES)
        f.write(fat_bytes)
        # Data clusters
        for start_clus, payload in cluster_writes:
            lba = DATA_START_LBA + (start_clus - ROOT_CLUSTER) * SEC_PER_CLUS
            f.seek(lba * SECTOR_BYTES)
            f.write(payload)
        # Each file owns one contiguous allocation. Stream it with bounded memory.
        for first, source, size in files:
            f.seek((DATA_START_LBA + (first - ROOT_CLUSTER) * SEC_PER_CLUS) * SECTOR_BYTES)
            with source.open("rb") as stream:
                remaining = size
                while remaining:
                    chunk = stream.read(min(remaining, 1024 * 1024))
                    if not chunk:
                        raise ValueError(f"File shrank during export: {source}")
                    f.write(chunk)
                    remaining -= len(chunk)
                if stream.read(1):
                    raise ValueError(f"File grew during export: {source}")

    return used_clusters, free_clusters


def _read_at(f, offset: int, size: int) -> bytes:
    f.seek(offset)
    data = f.read(size)
    if len(data) != size:
        raise ValueError(f"Short read at offset {offset}: got {len(data)}, expected {size}")
    return data


def _chain(fat: bytes, clus: int, claimed: set[int], name: str):
    """Walk a required FAT chain once. Free, reserved and bad clusters are invalid."""
    while True:
        if not ROOT_CLUSTER <= clus <= MAX_CLUSTER or clus in claimed:
            raise ValueError(f"Invalid or shared FAT cluster {clus} in {name}")
        claimed.add(clus)
        yield clus
        clus = struct.unpack_from("<I", fat, clus * 4)[0] & 0x0FFFFFFF
        if clus >= 0x0FFFFFF8:
            return


def _read_fat32_dir(f, base_offset: int, fat1: bytes, start_clus: int, claimed: set[int], name: str) -> dict[str, tuple[int, int, int]]:
    """Return {lowercase_name: (attr, first_cluster, size)} for a FAT32 directory."""
    raw = bytearray()
    for clus in _chain(fat1, start_clus, claimed, name):
        if len(raw) >= 65536 * 32:
            raise ValueError(f"FAT directory too large: {name}")
        off = base_offset + (DATA_START_LBA + (clus - 2) * SEC_PER_CLUS) * SECTOR_BYTES
        raw.extend(_read_at(f, off, CLUSTER_BYTES))

    entries: dict[str, tuple[int, int, int]] = {}
    lfn_parts: list[tuple[int, str]] = []
    lfn_csum: int | None = None
    for i in range(0, len(raw), 32):
        e = raw[i : i + 32]
        if e[0] == 0x00:
            break
        if e[0] == 0xE5:
            lfn_parts.clear()
            lfn_csum = None
            continue
        attr = e[11]
        if attr == 0x0F:
            seq = e[0] & 0x1F
            csum = e[13]
            units = (
                struct.unpack_from("<5H", e, 1)
                + struct.unpack_from("<6H", e, 14)
                + struct.unpack_from("<2H", e, 28)
            )
            chars = []
            for u in units:
                if u in (0x0000, 0xFFFF):
                    break
                chars.append(chr(u))
            if e[0] & 0x40:
                lfn_parts = [(seq, "".join(chars))]
                lfn_csum = csum
            elif lfn_csum == csum:
                lfn_parts.append((seq, "".join(chars)))
            else:
                lfn_parts.clear()
                lfn_csum = None
            continue
        if attr & 0x08:  # volume label
            lfn_parts.clear()
            lfn_csum = None
            continue

        name83 = bytes(e[0:11])
        first_clus = (struct.unpack_from("<H", e, 20)[0] << 16) | struct.unpack_from("<H", e, 26)[0]
        size = struct.unpack_from("<I", e, 28)[0]

        stem = name83[0:8].rstrip(b" ").decode("ascii", "replace")
        ext = name83[8:11].rstrip(b" ").decode("ascii", "replace")
        short_str = f"{stem}.{ext}" if ext else stem

        if lfn_parts and lfn_csum == _short_checksum(name83):
            lfn_parts.sort(key=lambda t: t[0])
            full_name = "".join(t[1] for t in lfn_parts)
        else:
            full_name = short_str
        lfn_parts.clear()
        lfn_csum = None
        entries[full_name.lower()] = (attr, first_clus, size)
        entries[short_str.lower()] = (attr, first_clus, size)
    return entries


def verify_esp_stream(path: pathlib.Path, base_offset: int = 0) -> None:
    """Mirror GaokunBootLog.h:65-107, GaokunNvme.h:80-118, and GaokunWifiFw.h:22-26."""
    with path.open("rb") as f:
        _read_at(f, base_offset + (TOTAL_SECS - 1) * SECTOR_BYTES, SECTOR_BYTES)
        boot0 = _read_at(f, base_offset, SECTOR_BYTES)
        boot6 = _read_at(f, base_offset + 6 * SECTOR_BYTES, SECTOR_BYTES)
        if boot0 != boot6:
            raise ValueError("MAC27EFI backup boot sector (LBA 6) does not match LBA 0 (GaokunNvme.h:97)")

        if boot0[510] != 0x55 or boot0[511] != 0xAA:
            raise ValueError("MAC27EFI missing 0x55AA signature")
        word11 = struct.unpack_from("<I", boot0, 11)[0]
        if word11 != 0x20080200 or boot0[15] != 0 or boot0[16] != 2 or struct.unpack_from("<I", boot0, 17)[0] != 0:
            raise ValueError(f"MAC27EFI BPB mismatch: word(11)=0x{word11:08x}, rsvd_hi={boot0[15]}, nfats={boot0[16]}")
        tot32 = struct.unpack_from("<I", boot0, 32)[0]
        fsz32 = struct.unpack_from("<I", boot0, 36)[0]
        extf = struct.unpack_from("<I", boot0, 40)[0]
        rootc = struct.unpack_from("<I", boot0, 44)[0]
        serial = struct.unpack_from("<I", boot0, 67)[0]
        if tot32 != TOTAL_SECS:
            raise ValueError(f"MAC27EFI total sectors = {tot32}, expected {TOTAL_SECS}")
        if fsz32 != SECTORS_PER_FAT:
            raise ValueError(f"MAC27EFI sectors_per_fat = {fsz32}, expected {SECTORS_PER_FAT} (GaokunBootLog.h:66)")
        if extf != 0 or rootc != ROOT_CLUSTER:
            raise ValueError(f"MAC27EFI extFlags={extf}, rootCluster={rootc}")
        if serial != MAC27EFI_SERIAL:
            raise ValueError(f"MAC27EFI serial = 0x{serial:08x}, expected 0x{MAC27EFI_SERIAL:08x}")
        if boot0[71:90] != MAC27EFI_LABEL + MAC27EFI_FSTYPE:
            raise ValueError(f"MAC27EFI label/fs = {boot0[71:90]!r}, expected {(MAC27EFI_LABEL + MAC27EFI_FSTYPE)!r}")

        fat1 = _read_at(f, base_offset + RESERVED_SECS * SECTOR_BYTES, SECTORS_PER_FAT * SECTOR_BYTES)
        fat2 = _read_at(f, base_offset + (RESERVED_SECS + SECTORS_PER_FAT) * SECTOR_BYTES, SECTORS_PER_FAT * SECTOR_BYTES)
        if fat1 != fat2:
            raise ValueError("MAC27EFI FAT1 != FAT2")
        fat1_entry1 = struct.unpack_from("<I", fat1, 4)[0]
        if (fat1_entry1 & 0x0C000000) != 0x0C000000:
            raise ValueError(f"MAC27EFI FAT[1]=0x{fat1_entry1:08x} missing clean flags 0x0C000000")
        fat1_root = struct.unpack_from("<I", fat1, ROOT_CLUSTER * 4)[0] & 0x0FFFFFFF
        if fat1_root < 0x0FFFFFF8:
            raise ValueError(f"MAC27EFI root directory is multi-cluster (FAT[2]=0x{fat1_root:08x})")

        # Exact root dir scan for GK3LOG.BIN (GaokunBootLog.h:76-88)
        root_raw = _read_at(f, base_offset + DATA_START_LBA * SECTOR_BYTES, CLUSTER_BYTES)
        found_log: list[tuple[int, int]] = []
        for off in range(0, CLUSTER_BYTES, 32):
            e = root_raw[off : off + 32]
            if e[0] == 0x00:
                break
            if e[0] == 0xE5 or e[11] == 0x0F or (e[11] & 0x08):
                continue
            if e[0:11] == GK3LOG_NAME_83:
                if e[11] != 0x20:
                    raise ValueError(f"GK3LOG.BIN attr=0x{e[11]:02x}, expected 0x20")
                start_c = (struct.unpack_from("<H", e, 20)[0] << 16) | struct.unpack_from("<H", e, 26)[0]
                sz = struct.unpack_from("<I", e, 28)[0]
                found_log.append((start_c, sz))
        if len(found_log) != 1:
            raise ValueError(f"Expected exactly 1 GK3LOG.BIN in root dir, found {len(found_log)}")
        log_start, log_size = found_log[0]
        if log_size != GK3LOG_BYTES or log_start < 3 or log_start + GK3LOG_CLUSTERS > MAX_CLUSTER + 1:
            raise ValueError(f"GK3LOG.BIN invalid start={log_start} size={log_size}")

        for idx in range(GK3LOG_CLUSTERS):
            c = log_start + idx
            val = struct.unpack_from("<I", fat1, c * 4)[0] & 0x0FFFFFFF
            if idx + 1 < GK3LOG_CLUSTERS:
                if val != c + 1:
                    raise ValueError(f"GK3LOG.BIN fragmented at cluster {c}: next=0x{val:x}")
            else:
                if val < 0x0FFFFFF8:
                    raise ValueError(f"GK3LOG.BIN bad EOF at cluster {c}: 0x{val:x}")

        log_head = _read_at(
            f, base_offset + (DATA_START_LBA + (log_start - 2) * SEC_PER_CLUS) * SECTOR_BYTES, 32
        )
        if log_head != GK3LOG_MARKER:
            raise ValueError(f"GK3LOG.BIN header mismatch: {log_head.hex()} != {GK3LOG_MARKER.hex()}")

        # Verify all required boot & Wi-Fi firmware files are reachable via standard FAT32 traversal
        claimed: set[int] = set()
        directories = {}
        def check_file(rel: str) -> bytes:
            parts = rel.split("/")
            cur_clus = ROOT_CLUSTER
            for idx, part in enumerate(parts):
                parent = "/".join(parts[:idx]) or "/"
                if parent not in directories:
                    directories[parent] = _read_fat32_dir(f, base_offset, fat1, cur_clus, claimed, parent)
                dmap = directories[parent]
                key = part.lower()
                if key not in dmap:
                    raise ValueError(f"Missing required ESP path: {rel}")
                attr, clus, sz = dmap[key]
                is_last = idx == len(parts) - 1
                if is_last:
                    if attr & 0x10:
                        raise ValueError(f"Expected file but got dir: {rel}")
                    if sz == 0:
                        raise ValueError(f"Required ESP file is empty: {rel}")
                    if rel == MENU and sz > 1024 * 1024:
                        raise ValueError("Oversize boot menu")
                    data = bytearray()
                    clusters = 0
                    for cluster in _chain(fat1, clus, claimed, rel):
                        clusters += 1
                        if clusters > math.ceil(sz / CLUSTER_BYTES):
                            raise ValueError(f"FAT chain too long: {rel}")
                        if rel == MENU:
                            lba = DATA_START_LBA + (cluster - ROOT_CLUSTER) * SEC_PER_CLUS
                            data.extend(_read_at(f, base_offset + lba * SECTOR_BYTES, CLUSTER_BYTES))
                    if clusters != math.ceil(sz / CLUSTER_BYTES):
                        raise ValueError(f"FAT chain length does not match file size: {rel}")
                    return bytes(data[:sz])
                else:
                    if not (attr & 0x10):
                        raise ValueError(f"Expected dir in path: {rel}")
                    cur_clus = clus
            raise ValueError(f"Invalid ESP path: {rel}")

        menu = {rel: check_file(rel) for rel in REQUIRED_ESP_PATHS}[MENU]
        for rel in _menu_paths(menu):
            check_file(rel)


@dataclass
class GptEntry:
    slot: int
    part_type: uuid.UUID
    part_guid: uuid.UUID
    first_lba: int
    last_lba: int
    name: str

    @property
    def sectors(self) -> int:
        return self.last_lba - self.first_lba + 1


def _parse_gpt(f, disk_sectors: int) -> list[GptEntry]:
    def check_header(lba: int) -> tuple[int, int, int, int, int, int]:
        hdr = _read_at(f, lba * SECTOR_BYTES, SECTOR_BYTES)
        if hdr[0:8] != b"EFI PART":
            raise ValueError(f"Missing EFI PART signature at LBA {lba}")
        hdr_size = struct.unpack_from("<I", hdr, 12)[0]
        hdr_crc = struct.unpack_from("<I", hdr, 16)[0]
        if hdr_size < 92 or hdr_size > SECTOR_BYTES:
            raise ValueError(f"Invalid GPT header size {hdr_size} at LBA {lba}")
        copy = bytearray(hdr[:hdr_size])
        copy[16:20] = b"\x00\x00\x00\x00"
        if (zlib.crc32(copy) & 0xFFFFFFFF) != hdr_crc:
            raise ValueError(f"GPT header CRC mismatch at LBA {lba}")
        cur_lba, alt_lba, first_u, last_u = struct.unpack_from("<QQQQ", hdr, 24)
        part_lba, count, entsz, part_crc = struct.unpack_from("<QIII", hdr, 72)
        if cur_lba != lba:
            raise ValueError(f"GPT current_lba={cur_lba} != {lba}")
        if entsz != 128 or count < 1 or count > 256:
            raise ValueError(f"Unexpected GPT entry geometry count={count} entsz={entsz}")
        arr = _read_at(f, part_lba * SECTOR_BYTES, count * entsz)
        if (zlib.crc32(arr) & 0xFFFFFFFF) != part_crc:
            raise ValueError(f"GPT partition array CRC mismatch at LBA {lba}")
        return alt_lba, first_u, last_u, part_lba, count, part_crc

    alt_lba, first_u, last_u, part_lba, count, part_crc = check_header(1)
    if alt_lba != disk_sectors - 1:
        raise ValueError(f"Primary GPT backup_lba={alt_lba} != disk_sectors-1 ({disk_sectors - 1})")
    b_alt, b_first, b_last, _, b_count, b_crc = check_header(alt_lba)
    if (b_alt, b_first, b_last, b_count, b_crc) != (1, first_u, last_u, count, part_crc):
        raise ValueError("Primary and backup GPT headers/arrays do not match")

    raw_arr = _read_at(f, part_lba * SECTOR_BYTES, count * 128)
    entries: list[GptEntry] = []
    for i in range(count):
        e = raw_arr[i * 128 : (i + 1) * 128]
        if e[0:16] == b"\x00" * 16:
            continue
        ptype = uuid.UUID(bytes_le=e[0:16])
        pguid = uuid.UUID(bytes_le=e[16:32])
        flba, llba = struct.unpack_from("<QQ", e, 32)
        if flba < first_u or llba > last_u or llba < flba:
            raise ValueError(f"GPT slot {i + 1} out of usable range: {flba}..{llba}")
        raw_name = e[56:128].decode("utf-16le", "replace").split("\x00", 1)[0]
        entries.append(GptEntry(i + 1, ptype, pguid, flba, llba, raw_name))

    # Non-overlap check (GaokunNvmeGpt.h)
    ordered = sorted(entries, key=lambda x: x.first_lba)
    for a, b in zip(ordered, ordered[1:]):
        if a.last_lba >= b.first_lba:
            raise ValueError(
                f"Overlapping GPT partitions: p{a.slot} ({a.first_lba}..{a.last_lba}) "
                f"vs p{b.slot} ({b.first_lba}..{b.last_lba})"
            )
    return entries


def verify_nvme_disk(disk_path: pathlib.Path, layout_path: pathlib.Path, disk_bytes: int | None = None) -> None:
    layout = json.loads(layout_path.read_text())
    want_store_guid = uuid.UUID(layout["store_guid"])
    want_container_uuid = uuid.UUID(layout["container"])
    want_store_bytes = int(layout["bytes"])
    if want_store_bytes % (1024 * 1024) != 0:
        raise ValueError(f"layout.json bytes {want_store_bytes} is not 1 MiB aligned")
    want_store_sectors = want_store_bytes // SECTOR_BYTES

    with disk_path.open("rb") as f:
        if disk_bytes is None:
            f.seek(0, 2)
            disk_bytes = f.tell()
        if disk_bytes % SECTOR_BYTES != 0 or disk_bytes < 64 * SECTOR_BYTES:
            raise ValueError(f"Invalid disk size {disk_bytes}")
        disk_sectors = disk_bytes // SECTOR_BYTES
        entries = _parse_gpt(f, disk_sectors)

        esp_matches = [
            e
            for e in entries
            if e.part_type == MAC27EFI_PART_TYPE
            and e.part_guid == MAC27EFI_PART_GUID
            and e.sectors == TOTAL_SECS
        ]
        if len(esp_matches) != 1:
            raise ValueError(
                f"Expected 1 MAC27EFI partition (PARTUUID={MAC27EFI_PART_GUID}, {TOTAL_SECS} sectors), "
                f"found {len(esp_matches)}"
            )
        esp = esp_matches[0]
        if esp.first_lba % 2048 != 0:
            raise ValueError(f"MAC27EFI p{esp.slot} start LBA {esp.first_lba} is not 1 MiB aligned")

        macos_matches = [
            e
            for e in entries
            if e.part_type == APFS_PART_TYPE
            and e.name == "macOS"
            and e.part_guid == want_store_guid
        ]
        if len(macos_matches) != 1:
            raise ValueError(
                f"Expected 1 Apple_APFS partition named 'macOS' with PARTUUID={want_store_guid}, "
                f"found {len(macos_matches)}"
            )
        mac = macos_matches[0]
        if mac.sectors != want_store_sectors:
            raise ValueError(
                f"macOS p{mac.slot} sectors={mac.sectors} != layout.json {want_store_sectors}"
            )
        if mac.first_lba % 2048 != 0:
            raise ValueError(f"macOS p{mac.slot} start LBA {mac.first_lba} is not 1 MiB aligned")

        # Verify APFS NXSB superblock (GaokunNvmeBlock.h / GaokunNvmeGpt.h)
        nxsb = _read_at(f, mac.first_lba * SECTOR_BYTES, 4096)
        magic = nxsb[32:36]
        if magic != b"NXSB":
            raise ValueError(f"macOS p{mac.slot} missing APFS NXSB magic (got {magic!r})")
        blk_size = struct.unpack_from("<I", nxsb, 36)[0]
        blk_count = struct.unpack_from("<Q", nxsb, 40)[0]
        cont_uuid = uuid.UUID(bytes=nxsb[72:88])
        if blk_size != 4096:
            raise ValueError(f"APFS block size {blk_size} != 4096")
        if blk_count != want_store_bytes // 4096:
            raise ValueError(f"APFS block count {blk_count} != {want_store_bytes // 4096}")
        if cont_uuid != want_container_uuid:
            raise ValueError(f"APFS container UUID {cont_uuid} != layout.json {want_container_uuid}")

    verify_esp_stream(disk_path, base_offset=esp.first_lba * SECTOR_BYTES)
    print(
        f"NVMe verification PASSED for {disk_path}:\n"
        f"  GPT: {len(entries)} valid non-overlapping partitions, primary & backup CRCs match\n"
        f"  MAC27EFI: p{esp.slot} LBA {esp.first_lba}..{esp.last_lba} ({esp.sectors} sectors, BPB, FAT copies, log and menu file chains OK)\n"
        f"  macOS:    p{mac.slot} LBA {mac.first_lba}..{mac.last_lba} ({mac.sectors} sectors, APFS NXSB UUID={cont_uuid} OK)"
    )


def main() -> int:
    ap = argparse.ArgumentParser(description="Build & verify gaokun3 Phase 2 NVMe MAC27EFI and GPT/APFS layout.")
    sub = ap.add_subparsers(dest="cmd", required=True)

    b = sub.add_parser("build-image", help="Build a 1 GiB BPB-compliant MAC27EFI FAT32 image from esp-export.")
    b.add_argument("--esp-dir", type=pathlib.Path, required=True)
    b.add_argument("--out", type=pathlib.Path, required=True)

    ve = sub.add_parser("verify-esp", help="Verify a MAC27EFI raw FAT32 image or partition device.")
    ve.add_argument("--image", type=pathlib.Path, required=True)

    vn = sub.add_parser("verify-nvme", help="Read-only pre-flight verification of /dev/nvme0n1 against layout.json.")
    vn.add_argument("--disk", type=pathlib.Path, required=True)
    vn.add_argument("--layout", type=pathlib.Path, required=True)

    args = ap.parse_args()
    try:
        if args.cmd == "build-image":
            build_mac27efi_image(args.esp_dir, args.out)
        elif args.cmd == "verify-esp":
            verify_esp_stream(args.image, base_offset=0)
            print(f"MAC27EFI verification PASSED: {args.image}")
        elif args.cmd == "verify-nvme":
            verify_nvme_disk(args.disk, args.layout)
    except Exception as exc:
        print(f"ERROR: {exc}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
