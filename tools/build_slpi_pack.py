#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build a deterministic, read-only SLPI FastRPC apps_std VFS pack (GK3SVFS1).

Verifies exact SHA-256 digests of the pinned Huawei MateBook E Go (gaokun3)
SC8280XP sensor companion inputs without committing proprietary files to git:
  - RSCS.bin from gaokun3/firmware @ 922f5fb76687908e2971b4c8880ee4becad9c03e
  - 34 sensor config/socinfo files from gaokun3/packages @ 7e1ec179def782f8e3b7d278ecf104e40b1ffd83

Output is installed on the tablet at:
  /private/var/db/gaokun-slpi/slpi-vfs.pack  (root:wheel, mode 0444)
"""
from __future__ import annotations

import argparse
from hashlib import sha256
import os
from pathlib import Path
import struct
import sys

MAGIC = b"GK3SVFS1"
VERSION = 1
HEADER_BYTES = 64
ENTRY_BYTES = 16

FIRMWARE_COMMIT = "922f5fb76687908e2971b4c8880ee4becad9c03e"
PACKAGES_COMMIT = "7e1ec179def782f8e3b7d278ecf104e40b1ffd83"

RSCS_REL = "hexagonrpcd-root/dsp/sdsp/RSCS.bin"
RSCS_VFS_PATH = "/usr/lib/qcom/adsp/RSCS.bin"
RSCS_SHA256 = "a8f15b3dbb6636d50d1de2798d3530b1054b9b24f8409fd294f34e751ce1063d"

# Deterministic output digest matching board/gaokun3/native/GaokunSlpiVfs.h
EXPECTED_PACK_BYTES = 56672
EXPECTED_PACK_SHA256 = "929933e469837af09b6c85abe0931f385290eeab0dfc9d3f1cfd1ca8128f07f3"

# Exact pinned inputs from gaokun3/packages files/gaokun3-sensors/SHA256SUMS
# Tuple: (relative source path under sensors-dir, VFS path, expected raw SHA-256, normalize_crlf)
SENSOR_FILES: tuple[tuple[str, str, str, bool], ...] = (
    ("hexagonrpcd-root/sensors/config/8280_qrd_sh3001_0.json",
     "/vendor/etc/sensors/config/8280_qrd_sh3001_0.json",
     "ed520b8752634db3930da2ec02ce4da65b9c5e51156ef422c463849ab6d26288", True),
    ("hexagonrpcd-root/sensors/config/8280_qrd_sy3133cs_0.json",
     "/vendor/etc/sensors/config/8280_qrd_sy3133cs_0.json",
     "fbbcb97d9b563a235489908aae3428df29b219d7daf40cfeef7cb2630d40a6ad", True),
    ("hexagonrpcd-root/sensors/config/8280_qrd_t1000_0.json",
     "/vendor/etc/sensors/config/8280_qrd_t1000_0.json",
     "7555bf786eb370209694f32ccaae69b6eacc28fa8f46a1399a6a5a9fb191846d", True),
    ("hexagonrpcd-root/sensors/config/8280_qrd_tcs3701.json",
     "/vendor/etc/sensors/config/8280_qrd_tcs3701.json",
     "9de3626410fa38230338200a615f306336cbc9178b6e513bf5e72ac6d4cb435d", True),
    ("hexagonrpcd-root/sensors/config/default_sensors.json",
     "/vendor/etc/sensors/config/default_sensors.json",
     "4c1823bb9dc952e521eaa57ddc9be6e260dd40482917bc816a9bd2e40fa376d2", True),
    ("hexagonrpcd-root/sensors/config/sh3001_0.json",
     "/vendor/etc/sensors/config/sh3001_0.json",
     "c22c5c844ecd3657dacfc7295393caefe81e8b411b8c815c90f2379be9517581", True),
    ("hexagonrpcd-root/sensors/config/sns_amd.json",
     "/vendor/etc/sensors/config/sns_amd.json",
     "684b3f3f3971429c78b7aebf6f0183812f7a0876c7ada4afa0226d9b9e1fadb6", True),
    ("hexagonrpcd-root/sensors/config/sns_amd_sw_disabled.json",
     "/vendor/etc/sensors/config/sns_amd_sw_disabled.json",
     "8571a0e315d72d07a192f678d1e0ad9b90e5d84a328e9d5a1c0ac8ec18f41347", True),
    ("hexagonrpcd-root/sensors/config/sns_amd_sw_enabled.json",
     "/vendor/etc/sensors/config/sns_amd_sw_enabled.json",
     "1360edbe5f1bae88d52231348196271b0036e89cc6e16f31e3267a3d9134c24e", True),
    ("hexagonrpcd-root/sensors/config/sns_aont.json",
     "/vendor/etc/sensors/config/sns_aont.json",
     "e635f641b0ef34e7f232e21518df475907e9820d8f95394c17811d280c1d47fd", True),
    ("hexagonrpcd-root/sensors/config/sns_ccd.json",
     "/vendor/etc/sensors/config/sns_ccd.json",
     "2033c01a4f39f7cba4f62bbe7b20e8fa354a0b0ff866cc4f548573df08f14988", True),
    ("hexagonrpcd-root/sensors/config/sns_cm.json",
     "/vendor/etc/sensors/config/sns_cm.json",
     "668492dd7ba5d9a72f321a7826bbc562c49c055471dd08c481f87b62e6f30240", True),
    ("hexagonrpcd-root/sensors/config/sns_dae.json",
     "/vendor/etc/sensors/config/sns_dae.json",
     "dbcad8542fa47b2d89f6d9a9dc68957577f2a2b8f84334f23f1c3bd97f873f6d", True),
    ("hexagonrpcd-root/sensors/config/sns_device_orient.json",
     "/vendor/etc/sensors/config/sns_device_orient.json",
     "cd27ada256ee2a9b7fa6b16765d21830914d887576b14b51d24e5e1c6ca55a06", True),
    ("hexagonrpcd-root/sensors/config/sns_diag_filter.json",
     "/vendor/etc/sensors/config/sns_diag_filter.json",
     "014274fb1659eda999235152a89c18eaa4df99979506091f7035a8783e88bdd6", True),
    ("hexagonrpcd-root/sensors/config/sns_fmv.json",
     "/vendor/etc/sensors/config/sns_fmv.json",
     "7d2a67e66a18c89cbd38ab73d5d9d6a269695b94399244b2f07973ca575634a4", True),
    ("hexagonrpcd-root/sensors/config/sns_geomag_rv.json",
     "/vendor/etc/sensors/config/sns_geomag_rv.json",
     "c5e94f9edfaaa986ebc32ac605bd22fc53550303e1f6e71b35ffbd93e577de5e", True),
    ("hexagonrpcd-root/sensors/config/sns_gyro_cal.json",
     "/vendor/etc/sensors/config/sns_gyro_cal.json",
     "491a656b28298f83a86a37942995eb4b79320f4ee3f41f6a0b242279f7aed80a", True),
    ("hexagonrpcd-root/sensors/config/sns_mag_cal.json",
     "/vendor/etc/sensors/config/sns_mag_cal.json",
     "7ed05857d00b0cb5e4b0bf06fd80c55da95e40b4d5ff628ec6c0eec36d47202c", True),
    ("hexagonrpcd-root/sensors/config/sns_rmd.json",
     "/vendor/etc/sensors/config/sns_rmd.json",
     "4a299dc738929bfe3295d2f4c5994b32887c9aace4e7689a051b964fe6dd4442", True),
    ("hexagonrpcd-root/sensors/config/sns_rotv.json",
     "/vendor/etc/sensors/config/sns_rotv.json",
     "717297fc449906d2b17a737aeb177941f584947b603c17bf8b5b9752b7140ee2", True),
    ("hexagonrpcd-root/sensors/config/sns_tilt_sw_disabled.json",
     "/vendor/etc/sensors/config/sns_tilt_sw_disabled.json",
     "30925c539d0af2b126a19ec81a20b508b5544524ad8d3ec91bd8eb6cbd7918db", True),
    ("hexagonrpcd-root/sensors/config/stm_lid_angle.json",
     "/vendor/etc/sensors/config/stm_lid_angle.json",
     "fa17a840d28ee8833d25efb551f6374772fb9891b42ecbb403f707072348976b", True),
    ("hexagonrpcd-root/sensors/config/sy3133cs_0.json",
     "/vendor/etc/sensors/config/sy3133cs_0.json",
     "f8dd424233311be61241ec42c2df3c64e5c4a375572e3ac3eea4cc138274ca4c", True),
    ("hexagonrpcd-root/sensors/config/t1000_0.json",
     "/vendor/etc/sensors/config/t1000_0.json",
     "75ccc8e7445809b3c7688ae2df8e998167175de0eaada42626ba51f7b6f2c876", True),
    ("hexagonrpcd-root/sensors/config/tcs3701.json",
     "/vendor/etc/sensors/config/tcs3701.json",
     "dc2d72ce965a4abd637a205d215043232aa321ba811a9b9cd33623a9c9e48c2b", True),
    ("hexagonrpcd-root/sensors/sns_reg.conf",
     "/vendor/etc/sensors/sns_reg_config",
     "abc4a533c9d66a3fe3625b229966d647b7706e4b00a422672647dc2915317931", True),
    ("hexagonrpcd-root/socinfo/hw_platform",
     "/sys/devices/soc0/hw_platform",
     "65ea1fe173547eec6e7a33da96b3d4f57c318a51ef7677a288287b4e87e3bfa6", True),
    ("hexagonrpcd-root/socinfo/platform_subtype",
     "/sys/devices/soc0/platform_subtype",
     "c80c3db2b2cb606bacf75bac6c2e4b9221e58958b5c800a6b0031b726c3f4bc1", True),
    ("hexagonrpcd-root/socinfo/platform_subtype_id",
     "/sys/devices/soc0/platform_subtype_id",
     "9a271f2a916b0b6ee6cecb2426f0b3206ef074578be55d9bc94f6f3fe3ab86aa", True),
    ("hexagonrpcd-root/socinfo/platform_version",
     "/sys/devices/soc0/platform_version",
     "0f3633c0ecb81f7639c3fe70873b438e74fb8960c68f7c39e6a8eac795e70a32", True),
    ("hexagonrpcd-root/socinfo/revision",
     "/sys/devices/soc0/revision",
     "08423c1ee488176f64566989e4dddd157093b0294c16e0c906f1cbd23bacaa11", True),
    ("hexagonrpcd-root/socinfo/soc_id",
     "/sys/devices/soc0/soc_id",
     "e3eebf5db7f62a8a42bdea11ff52c2e05664e676fb96fe668d51a960f7e6165e", True),
    ("hexagonrpcd-root/sensors/registry/registry",
     "/persist/sensors/registry/registry/registry",
     "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855", False),
)


def align8(value: int) -> int:
    return (value + 7) & ~7


def validate_vfs_path(path: str) -> bytes:
    raw = path.encode("ascii")
    if not path.startswith("/") or path == "/" or path.endswith("/") or "//" in path:
        raise ValueError(f"invalid VFS path: {path!r}")
    if "\r" in path or "\n" in path or "\x00" in path:
        raise ValueError(f"control character in VFS path: {path!r}")
    parts = path.split("/")[1:]
    if any(p in ("", ".", "..") for p in parts):
        raise ValueError(f"unnormalized VFS path: {path!r}")
    if len(raw) >= 224:
        raise ValueError(f"VFS path too long: {path!r}")
    return raw


def encode_pack(entries: list[tuple[str, bytes]]) -> bytes:
    """Serialize sorted (vfs_path, payload) pairs into a deterministic GK3SVFS1 pack."""
    if not entries or len(entries) > 256:
        raise ValueError(f"entry count out of range: {len(entries)}")
    ordered = sorted(entries, key=lambda item: item[0].encode("ascii"))
    seen: set[str] = set()
    validated: list[tuple[bytes, bytes]] = []
    for path, data in ordered:
        if path in seen:
            raise ValueError(f"duplicate VFS path: {path!r}")
        seen.add(path)
        validated.append((validate_vfs_path(path), data))

    count = len(validated)
    entries_off = HEADER_BYTES
    data_off = align8(entries_off + count * ENTRY_BYTES)

    # String pool immediately at data_off, then 8-byte aligned file payloads.
    str_blob = bytearray()
    path_offsets: list[tuple[int, int]] = []
    for pb, _ in validated:
        path_offsets.append((data_off + len(str_blob), len(pb)))
        str_blob.extend(pb)
        str_blob.append(0)
    while (data_off + len(str_blob)) & 7:
        str_blob.append(0)

    file_blob = bytearray()
    file_base = data_off + len(str_blob)
    data_offsets: list[tuple[int, int]] = []
    for _, data in validated:
        if data:
            while (file_base + len(file_blob)) & 7:
                file_blob.append(0)
            data_offsets.append((file_base + len(file_blob), len(data)))
            file_blob.extend(data)
        else:
            data_offsets.append((0, 0))
    while (file_base + len(file_blob)) & 7:
        file_blob.append(0)

    table = bytearray()
    for (p_off, p_len), (d_off, d_len) in zip(path_offsets, data_offsets):
        table.extend(struct.pack("<IIII", p_off, p_len, d_off, d_len))
    pad_after_table = b"\x00" * (data_off - (entries_off + len(table)))
    body = bytes(table) + pad_after_table + bytes(str_blob) + bytes(file_blob)
    total_bytes = HEADER_BYTES + len(body)
    payload_digest = sha256(body).digest()
    header = struct.pack(
        "<8sIIIIII32s",
        MAGIC,
        VERSION,
        0,
        count,
        entries_off,
        data_off,
        total_bytes,
        payload_digest,
    )
    assert len(header) == HEADER_BYTES
    return header + body


def verify_pack(pack: bytes) -> dict[str, bytes]:
    """Validate a GK3SVFS1 pack and return {vfs_path: payload}."""
    if len(pack) < HEADER_BYTES:
        raise ValueError("pack shorter than header")
    magic, ver, flags, count, entries_off, data_off, total_bytes, digest = struct.unpack_from(
        "<8sIIIIII32s", pack, 0
    )
    if magic != MAGIC or ver != VERSION or flags != 0:
        raise ValueError("invalid pack header")
    if total_bytes != len(pack) or entries_off != HEADER_BYTES:
        raise ValueError("pack size/offset mismatch")
    if count == 0 or count > 256 or data_off < entries_off + count * ENTRY_BYTES or data_off > total_bytes:
        raise ValueError("invalid pack entry table geometry")
    if sha256(pack[HEADER_BYTES:]).digest() != digest:
        raise ValueError("pack payload SHA-256 mismatch")
    out: dict[str, bytes] = {}
    prev: bytes | None = None
    for i in range(count):
        p_off, p_len, d_off, d_len = struct.unpack_from("<IIII", pack, entries_off + i * ENTRY_BYTES)
        if p_len == 0 or p_len >= 224 or p_off < data_off or p_off + p_len + 1 > total_bytes:
            raise ValueError(f"invalid path bounds at entry {i}")
        if pack[p_off + p_len] != 0:
            raise ValueError(f"missing NUL terminator at entry {i}")
        pb = pack[p_off : p_off + p_len]
        if prev is not None and pb <= prev:
            raise ValueError(f"entries not strictly sorted at entry {i}")
        prev = pb
        path = pb.decode("ascii")
        validate_vfs_path(path)
        if d_len == 0:
            if d_off != 0:
                raise ValueError(f"non-zero offset for empty entry {i}")
            data = b""
        else:
            if d_off < data_off or d_off + d_len > total_bytes:
                raise ValueError(f"invalid data bounds at entry {i}")
            data = pack[d_off : d_off + d_len]
        out[path] = data
    return out


def _read_checked(path: Path, expected_sha256: str, *, normalize_crlf: bool) -> bytes:
    if not path.is_file():
        raise FileNotFoundError(f"missing required input: {path}")
    raw = path.read_bytes()
    actual = sha256(raw).hexdigest()
    if actual != expected_sha256:
        raise ValueError(f"SHA-256 mismatch for {path}: got {actual}, want {expected_sha256}")
    return raw.replace(b"\r\n", b"\n") if normalize_crlf else raw


def resolve_rscs(rscs_arg: Path) -> Path:
    if rscs_arg.is_file():
        return rscs_arg
    for rel in (RSCS_REL, "companion/" + RSCS_REL, "dsp/sdsp/RSCS.bin", "RSCS.bin"):
        cand = rscs_arg / rel
        if cand.is_file():
            return cand
    return rscs_arg / RSCS_REL


def resolve_sensors_root(sensors_arg: Path) -> Path:
    for cand in (sensors_arg, sensors_arg / "files/gaokun3-sensors"):
        if (cand / "hexagonrpcd-root/sensors/sns_reg.conf").is_file():
            return cand
    return sensors_arg


def build_from_sources(rscs_source: Path, sensors_source: Path) -> bytes:
    entries: list[tuple[str, bytes]] = []
    rscs_path = resolve_rscs(rscs_source)
    entries.append((RSCS_VFS_PATH, _read_checked(rscs_path, RSCS_SHA256, normalize_crlf=False)))

    sensors_root = resolve_sensors_root(sensors_source)
    for rel, vfs_path, expected, norm in SENSOR_FILES:
        data = _read_checked(sensors_root / rel, expected, normalize_crlf=norm)
        entries.append((vfs_path, data))
    pack = encode_pack(entries)
    if len(pack) != EXPECTED_PACK_BYTES or sha256(pack).hexdigest() != EXPECTED_PACK_SHA256:
        raise ValueError("deterministic slpi-vfs.pack digest mismatch")
    return pack


def main(argv: list[str] | None = None) -> int:
    os.umask(0o077)
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--rscs", required=True, type=Path,
                    help="path to RSCS.bin or gaokun3/firmware checkout containing companion/hexagonrpcd-root/dsp/sdsp/RSCS.bin")
    ap.add_argument("--sensors-dir", required=True, type=Path,
                    help="path to gaokun3/packages checkout or files/gaokun3-sensors directory")
    ap.add_argument("--output", required=True, type=Path,
                    help="output path for deterministic slpi-vfs.pack")
    args = ap.parse_args(argv)

    pack = build_from_sources(args.rscs, args.sensors_dir)
    parsed = verify_pack(pack)
    out = args.output.expanduser().resolve()
    out.parent.mkdir(parents=True, exist_ok=True)
    tmp = out.with_suffix(out.suffix + ".tmp")
    tmp.write_bytes(pack)
    os.chmod(tmp, 0o644)
    tmp.replace(out)
    print(f"{sha256(pack).hexdigest()}  {len(pack)}B  {len(parsed)} files  {out}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
