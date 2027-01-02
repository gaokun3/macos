#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""CLI regression tests for tools/flash-gaokun3.sh (default read-only preflight, strict validation, write/backup)."""

from __future__ import annotations

import hashlib
import json
import os
from pathlib import Path
import shutil
import stat
import struct
import subprocess
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch
import uuid
import zlib

ROOT = Path(__file__).resolve().parents[1]
SCRIPT = ROOT / "tools/flash-gaokun3.sh"
ESP_TYPE = uuid.UUID("C12A7328-F81F-11D2-BA4B-00A0C93EC93B").bytes_le
APFS_TYPE = uuid.UUID("7C3457EF-0000-11AA-AA11-00306543ECAC").bytes_le
ESP_BYTES = 1 << 30
APFS_BYTES = 4 << 20  # 4 MiB mock container for fast unit testing


def _fletcher64(block: bytearray) -> bytes:
    a = b = 0
    for word in struct.unpack_from("<1022I", block, 8):
        a += word
        b += a
    mask = 0xFFFFFFFF
    lo = mask - (a + b) % mask
    hi = mask - (a + lo) % mask
    struct.pack_into("<II", block, 0, lo, hi)
    return bytes(block)


def _make_nxsb(size_bytes: int, container_uuid: str, volumes: dict[str, str] | None = None) -> bytes:
    """Build a valid minimal 7-block APFS container (NXSB + OMAP + OMAP B-tree + 4 APSB volumes)
    so strict APFS container & volume UUID verification exercises the real checkpoint/OMAP path."""
    if volumes is None:
        volumes = {
            "os": str(uuid.UUID(int=1)),
            "data": str(uuid.UUID(int=2)),
            "app": str(uuid.UUID(int=3)),
            "systemos": str(uuid.UUID(int=4)),
        }
    total_blocks = size_bytes // 4096
    # Block 0: NXSB (checkpoint descriptor at block 7, OMAP at block 1, fs_oids 1025..1028)
    sb = bytearray(4096)
    struct.pack_into("<QQI4x4sIQ", sb, 8, 1, 1, 1, b"NXSB", 4096, total_blocks)
    sb[72:88] = uuid.UUID(container_uuid).bytes
    struct.pack_into("<I", sb, 104, 1)    # NX_DESC_BLOCKS = 1
    struct.pack_into("<Q", sb, 112, 7)    # NX_DESC_BASE = 7
    struct.pack_into("<Q", sb, 160, 1)    # NX_OMAP = block 1
    struct.pack_into("<I", sb, 180, 4)    # NX_MAX_FS = 4
    fs_oids = [1025, 1026, 1027, 1028]
    for i, oid in enumerate(fs_oids):
        struct.pack_into("<Q", sb, 184 + i * 8, oid)
    sb_bytes = _fletcher64(sb)

    # Block 1: OMAP physical object pointing to B-tree root at block 2
    omap = bytearray(4096)
    struct.pack_into("<QQI", omap, 8, 1, 1, 0x0B)
    struct.pack_into("<Q", omap, 48, 2)   # omap_tree_oid = block 2
    omap_bytes = _fletcher64(omap)

    # Block 2: OMAP B-tree root leaf (BTNODE_ROOT | BTNODE_FIXED_KV_SIZE = 5), 4 entries
    tree = bytearray(4096)
    struct.pack_into("<QQI", tree, 8, 2, 1, 2)
    struct.pack_into("<HHI", tree, 32, 5, 0, 4)  # flags=ROOT|FIXED, level=0, nkeys=4
    struct.pack_into("<HH", tree, 40, 0, 16)     # toc_off=0, toc_len=4*4=16
    key_base = 56 + 16
    val_base = 4096 - 40
    for idx, oid in enumerate(fs_oids):
        k_off = idx * 16
        v_off = (idx + 1) * 16
        struct.pack_into("<HH", tree, 56 + idx * 4, k_off, v_off)
        struct.pack_into("<QQ", tree, key_base + k_off, oid, 1)
        struct.pack_into("<IIQ", tree, val_base - v_off, 0, 4096, 3 + idx)
    tree_bytes = _fletcher64(tree)

    # Blocks 3..6: 4 APSB volume superblocks (os, data, app, systemos)
    apsb_blocks = []
    for idx, role in enumerate(("os", "data", "app", "systemos")):
        ap = bytearray(4096)
        struct.pack_into("<QQI4x4sI", ap, 8, fs_oids[idx], 1, 0x0D, b"APSB", idx)
        ap[240:256] = uuid.UUID(volumes[role]).bytes
        apsb_blocks.append(_fletcher64(ap))

    # Block 7: Checkpoint NXSB copy (same xid=1)
    return sb_bytes + omap_bytes + tree_bytes + b"".join(apsb_blocks) + sb_bytes


def _make_bpb(serial_hex: str) -> bytes:
    bpb = bytearray(512)
    struct.pack_into("<HBHB", bpb, 11, 512, 8, 32, 2)
    struct.pack_into("<IIII", bpb, 32, ESP_BYTES // 512, 2048, 0, 2)
    struct.pack_into("<I", bpb, 67, int(serial_hex, 16))
    bpb[71:90] = b"MAC27EFI   FAT32   "
    bpb[510:512] = b"\x55\xaa"
    return bytes(bpb)


def _build_mock_gpt_disk(
    disk_path: Path,
    *,
    esp_name: str = "MAC27EFI",
    macos_name: str = "macOS",
    esp_type: bytes = ESP_TYPE,
    macos_type: bytes = APFS_TYPE,
    apfs_nxsb: bytes | None = None,
) -> None:
    esp_lba = 2048
    esp_secs = ESP_BYTES // 512
    mac_lba = esp_lba + esp_secs
    mac_secs = APFS_BYTES // 512
    end_lba = mac_lba + mac_secs + 64
    disk_id = uuid.uuid4().bytes_le
    entries = bytearray(128 * 128)

    def put_ent(slot: int, ptype: bytes, lo: int, count: int, name: str) -> None:
        struct.pack_into(
            "<16s16sQQ8x72s",
            entries,
            128 * (slot - 1),
            ptype,
            uuid.uuid4().bytes_le,
            lo,
            lo + count - 1,
            name.encode("utf-16le"),
        )

    put_ent(5, esp_type, esp_lba, esp_secs, esp_name)
    put_ent(6, macos_type, mac_lba, mac_secs, macos_name)
    arr_crc = zlib.crc32(entries) & 0xFFFFFFFF

    with disk_path.open("wb") as f:
        f.truncate((end_lba + 1) * 512)
        mbr = bytearray(512)
        mbr[450], mbr[454], mbr[510:512] = 0xEE, 1, b"\x55\xaa"
        f.seek(0)
        f.write(mbr)
        for cur, alt, tbl in ((1, end_lba, 2), (end_lba, 1, end_lba - 32)):
            hdr = bytearray(512)
            struct.pack_into(
                "<8sII8xQQQQ16sQIII",
                hdr,
                0,
                b"EFI PART",
                0x00010000,
                92,
                cur,
                alt,
                34,
                end_lba - 33,
                disk_id,
                tbl,
                128,
                128,
                arr_crc,
            )
            struct.pack_into("<I", hdr, 16, zlib.crc32(hdr[:92]) & 0xFFFFFFFF)
            f.seek(cur * 512)
            f.write(hdr)
            f.seek(tbl * 512)
            f.write(entries)
        if apfs_nxsb is not None:
            f.seek(mac_lba * 512)
            f.write(apfs_nxsb)


def _sha256(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        while chunk := f.read(1 << 20):
            h.update(chunk)
    return h.hexdigest()


@unittest.skipUnless(shutil.which("zstd"), "zstd is required for flash-gaokun3.sh tests")
class TestFlashScript(unittest.TestCase):
    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory(prefix="gk3-flash-test-")
        self.addCleanup(self._tmp.cleanup)
        self.root = Path(self._tmp.name)
        self.img_dir = self.root / "release"
        self.img_dir.mkdir()
        self.mock_bin = self.root / "bin"
        self.mock_bin.mkdir()
        self.log_file = self.root / "ops.log"

        self.disk = self.root / "nvme0n1"
        self.esp_part = self.root / "nvme0n1p5"
        self.mac_part = self.root / "nvme0n1p6"

        self.layout = {
            "build": "26C91",
            "os": str(uuid.uuid4()).upper(),
            "data": str(uuid.uuid4()).upper(),
            "app": str(uuid.uuid4()).upper(),
            "systemos": str(uuid.uuid4()).upper(),
            "container": str(uuid.uuid4()).upper(),
            "esp_guid": str(uuid.uuid4()).upper(),
            "store_guid": str(uuid.uuid4()).upper(),
            "esp_serial": "9865FA98",
            "bytes": APFS_BYTES,
        }
        (self.img_dir / "layout.json").write_text(json.dumps(self.layout, indent=2) + "\n", encoding="utf-8")

        # Create sparse 1 GiB MAC27EFI.img -> MAC27EFI.img.zst
        esp_raw = self.root / "esp.raw"
        with esp_raw.open("wb") as f:
            f.truncate(ESP_BYTES)
            f.seek(0)
            f.write(_make_bpb(self.layout["esp_serial"]))
        subprocess.run(["zstd", "-q", "-1", str(esp_raw), "-o", str(self.img_dir / "MAC27EFI.img.zst")], check=True)
        self.esp_raw_sha = _sha256(esp_raw)
        esp_raw.unlink()

        # Create sparse 4 MiB Shared.raw -> Shared.raw.zst
        self.nxsb = _make_nxsb(APFS_BYTES, self.layout["container"], self.layout)
        mac_raw = self.root / "shared.raw"
        with mac_raw.open("wb") as f:
            f.truncate(APFS_BYTES)
            f.seek(0)
            f.write(self.nxsb)
        subprocess.run(["zstd", "-q", "-1", str(mac_raw), "-o", str(self.img_dir / "Shared.raw.zst")], check=True)
        mac_raw.unlink()

        (self.img_dir / "SHA256SUMS").write_text(
            f"{_sha256(self.img_dir / 'MAC27EFI.img.zst')}  MAC27EFI.img.zst\n"
            f"{_sha256(self.img_dir / 'layout.json')}  layout.json\n",
            encoding="utf-8",
        )
        (self.img_dir / "Shared.raw.zst.sha256").write_text(
            f"{_sha256(self.img_dir / 'Shared.raw.zst')}  Shared.raw.zst\n",
            encoding="utf-8",
        )

        # Create mock disk + partition files
        _build_mock_gpt_disk(self.disk, apfs_nxsb=self.nxsb)
        with self.esp_part.open("wb") as f:
            f.truncate(ESP_BYTES)
        with self.mac_part.open("wb") as f:
            f.truncate(APFS_BYTES)
            f.seek(0)
            f.write(self.nxsb)

        self._install_mock_tools()

    def _write_tool(self, name: str, body: str) -> None:
        p = self.mock_bin / name
        p.write_text("#!/usr/bin/env bash\nset -euo pipefail\n" + body + "\n", encoding="utf-8")
        p.chmod(p.stat().st_mode | stat.S_IXUSR | stat.S_IXGRP | stat.S_IXOTH)

    def _install_mock_tools(self, *, mounted: str = "", include_findmnt: bool = True) -> None:
        self._write_tool(
            "lsblk",
            f"""
if [ "$1" = "-ndo" ] && [ "$2" = "TYPE" ]; then
  if [ "$3" = "{self.disk}" ]; then echo disk; else echo part; fi
elif [ "$1" = "-ndo" ] && [ "$2" = "PKNAME" ]; then
  echo "{self.disk}"
elif [ "$1" = "-ndo" ] && [ "$2" = "PARTN" ]; then
  case "$3" in
    *p5) echo 5 ;;
    *p6) echo 6 ;;
    *) exit 1 ;;
  esac
else
  exit 1
fi
""",
        )
        self._write_tool(
            "blockdev",
            """
if [ "$1" = "--getsize64" ]; then
  python3 -c 'import os,sys; print(os.path.getsize(sys.argv[1]))' "$2"
else
  exit 1
fi
""",
        )
        if include_findmnt:
            self._write_tool(
                "findmnt",
                f"""
if [ -n "{mounted}" ] && [ "${{3:-}}" = "{mounted}" ]; then
  echo "/mnt/busy"
  exit 0
fi
exit 1
""",
            )
        elif (self.mock_bin / "findmnt").exists():
            (self.mock_bin / "findmnt").unlink()

        self._write_tool("sgdisk", f'echo "sgdisk $*" >> "{self.log_file}"')
        self._write_tool("partprobe", f'echo "partprobe $*" >> "{self.log_file}"')
        real_dd = shutil.which("dd") or "/bin/dd"
        self._write_tool(
            "dd",
            f"""
for arg in "$@"; do
  case "$arg" in
    of=*) echo "dd_write $*" >> "{self.log_file}" ;;
  esac
done
# macOS dd does not support conv=fsync or status=progress; translate for mock file writes.
args=()
for arg in "$@"; do
  case "$arg" in
    iflag=fullblock) if [ "$OSTYPE" != "${{OSTYPE#linux}}" ]; then args+=("$arg"); fi ;;
    conv=fsync|status=progress|status=none) ;;
    bs=4M) args+=(bs=4194304) ;;
    *) args+=("$arg") ;;
  esac
done
exec "{real_dd}" "${{args[@]}}"
""",
        )
        if not shutil.which("sha256sum"):
            self._write_tool("sha256sum", 'exec shasum -a 256 "$@"')

    def _run(self, *args: str, extra_env: dict[str, str] | None = None, strip_path: bool = False,
             input_text: str | None = None) -> subprocess.CompletedProcess:
        env = dict(os.environ)
        env["LC_ALL"] = "C"
        env["LANG"] = "C"
        env["GK3_FLASH_TEST_MOCK_DEV"] = "1"
        env["GK3_FLASH_ALLOW_NONROOT"] = "1"
        base_path = "/usr/bin:/bin:/opt/homebrew/bin:/usr/local/bin"
        if strip_path:
            # Put only our mock_bin + python3/zstd/shasum/awk/cat/date/mkdir/sync/readlink
            isolated = self.root / "isolated_bin"
            isolated.mkdir(exist_ok=True)
            for tool in ("bash", "python3", "zstd", "shasum", "awk", "cat", "date", "mkdir", "sync", "readlink", "head", "basename", "id"):
                src = shutil.which(tool)
                if src and not (isolated / tool).exists():
                    (isolated / tool).symlink_to(src)
            env["PATH"] = f"{self.mock_bin}:{isolated}"
        else:
            env["PATH"] = f"{self.mock_bin}:{base_path}:{env.get('PATH', '')}"
        if extra_env:
            env.update(extra_env)
        return subprocess.run(["bash", str(SCRIPT), *args], capture_output=True, text=True, env=env,
                              input=input_text, stdin=None if input_text is not None else subprocess.DEVNULL)

    def test_interactive_wizard_esp_only_cancel_and_confirm(self) -> None:
        env = {"GK3_FLASH_SCAN_DISKS": str(self.disk)}
        # Mode 4 (manual) -> img dir, ESP, macOS; Enter on confirmation cancels.
        base = f"4\n{self.img_dir}\n{self.esp_part}\n{self.mac_part}\n"
        answers = base + "\n"
        r = self._run("-i", "--no-identity", extra_env=env, input_text=answers)
        self.assertEqual(r.returncode, 0, r.stderr + r.stdout)
        self.assertIn("Interactive Flash Wizard", r.stdout)
        self.assertIn("Step 3 · Choose an operation", r.stdout)
        self.assertNotIn("[3] Select Operation", r.stdout)
        self.assertIn("Equivalent CLI command", r.stdout)
        self.assertIn("--esp-dev", r.stdout)
        self.assertIn("ALL CHECKS PASSED", r.stdout)
        self.assertIn("Aborted by user", r.stdout)
        self.assertFalse(self.log_file.exists(), "cancelled wizard must not write")
        # Quit immediately.
        q = self._run("-i", extra_env=env, input_text="0\n")
        self.assertEqual(q.returncode, 0, q.stderr + q.stdout)
        self.assertIn("No changes made", q.stdout)
        # Chinese UI and conflict with --yes.
        z = self._run("-i", "--lang", "zh", extra_env=env, input_text="0\n")
        self.assertIn("交互式刷写向导", z.stdout)
        self.assertIn("第 3 步 · 选择操作", z.stdout)
        self.assertIn("[4] 覆盖指定的两个已有分区，会清空目标数据", z.stdout)
        c = self._run("-i", "--yes", extra_env=env, input_text="0\n")
        self.assertEqual(c.returncode, 2)
        # Confirm with 'yes' performs the write.
        w = self._run("-i", "--no-identity", extra_env=env, input_text=base + "yes\n")
        self.assertEqual(w.returncode, 0, w.stderr + w.stdout)
        self.assertIn("dd_write", self.log_file.read_text())

    def test_default_documented_command_is_readonly_preflight(self) -> None:
        res = self._run(
            "--esp-dev", str(self.esp_part),
            "--macos-dev", str(self.mac_part),
            "--dir", str(self.img_dir),
        )
        self.assertEqual(res.returncode, 0, res.stderr + res.stdout)
        self.assertIn("Read-only check passed", res.stdout)
        self.assertFalse(self.log_file.exists(), "default run must never invoke dd write or sgdisk")

    def test_full_onedrive_requires_paired_manifests(self) -> None:
        build = self.img_dir / "BUILD-INFO.txt"
        build.write_text("run=123\nfull_install_marker=READY\n")
        sums = self.img_dir / "SHA256SUMS"
        with sums.open("a") as out:
            out.write(f"{_sha256(build)}  {build.name}\n")
        shared = self.img_dir / "Shared.raw.zst.sha256"
        ready = self.img_dir / "READY"
        args = ("--esp-dev", str(self.esp_part), "--macos-dev", str(self.mac_part),
                "--dir", str(self.img_dir), "--no-identity")
        for bad in (None, "0" * 64):
            if bad:
                ready.write_text(f"{_sha256(sums)}  SHA256SUMS\n{bad}  {shared.name}\n")
            r = self._run(*args, "--yes")
            self.assertNotEqual(r.returncode, 0)
            self.assertIn("READY", r.stderr)
            self.assertFalse(self.log_file.exists())
        ready.write_text(f"{_sha256(sums)}  SHA256SUMS\n{_sha256(shared)}  {shared.name}\n")
        r = self._run(*args)
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertFalse(self.log_file.exists())

    def test_conflicting_yes_and_dry_run_rejected(self) -> None:
        res = self._run(
            "--esp-dev", str(self.esp_part),
            "--macos-dev", str(self.mac_part),
            "--dir", str(self.img_dir),
            "--yes", "--dry-run",
        )
        self.assertEqual(res.returncode, 2)

    def test_missing_findmnt_fails(self) -> None:
        self._install_mock_tools(include_findmnt=False)
        res = self._run(
            "--esp-dev", str(self.esp_part),
            "--macos-dev", str(self.mac_part),
            "--dir", str(self.img_dir),
            strip_path=True,
        )
        self.assertNotEqual(res.returncode, 0)
        self.assertIn("findmnt", res.stderr)

    def test_mounted_partition_rejected(self) -> None:
        self._install_mock_tools(mounted=str(self.esp_part))
        res = self._run(
            "--esp-dev", str(self.esp_part),
            "--macos-dev", str(self.mac_part),
            "--dir", str(self.img_dir),
        )
        self.assertNotEqual(res.returncode, 0)
        self.assertIn("mounted", res.stderr)

    def test_device_number_usage_guards(self) -> None:
        body = SCRIPT.read_text().split("check_linux_usage() {", 1)[1]
        body = body.split("<<'PY'\n", 1)[1].split("\nPY\n", 1)[0]
        ns = {"__name__": "usage_test"}
        exec(body, ns)
        reason = ns["busy_reason"]
        holders = self.root / "holders"
        holders.mkdir()
        swaps = "Filename Type Size Used Priority\n/dev/alias partition 32 1 -1\n"
        target = os.makedev(8, 5)
        mounts = "16 1 8:6 / /mnt rw - ext4 /dev/sda6 rw\n"
        active = SimpleNamespace(st_mode=stat.S_IFBLK, st_rdev=target)
        with patch("os.stat", return_value=active):
            self.assertIn("swap", reason(target, holders, swaps, mounts))
            active.st_rdev = os.makedev(8, 6)
            self.assertIsNone(reason(target, holders, swaps, mounts))
        self.assertIn("mounted", reason(target, holders, swaps, mounts.replace("8:6", "8:5")))
        with self.assertRaises(ValueError):
            reason(target, holders, "", mounts)
        with self.assertRaises(OSError):
            reason(target, holders / "missing", swaps, mounts)
        (holders / "dm-0").touch()
        self.assertIn("mapping", reason(target, holders, swaps, mounts))

    def test_mount_after_confirmation_stops_before_first_write(self) -> None:
        flag = self.root / "checked"
        self._write_tool("findmnt", f"""
if [ "$3" = "{self.mac_part}" ]; then
  if [ -e "{flag}" ]; then exit 0; fi
  : > "{flag}"
fi
exit 1
""")
        r = self._run("--esp-dev", str(self.esp_part), "--macos-dev", str(self.mac_part),
                      "--dir", str(self.img_dir), "--no-identity", "--yes")
        self.assertNotEqual(r.returncode, 0)
        self.assertIn("mounted", r.stderr)
        self.assertFalse(self.log_file.exists())

    def test_split_stream_uses_only_preflight_parts(self) -> None:
        image = self.img_dir / "Shared.raw.zst"
        stream = image.read_bytes()
        image.unlink()
        cut = len(stream) // 2
        with (self.img_dir / "Shared.raw.zst.sha256").open("a") as sums:
            for suffix, data in (("aa", stream[:cut]), ("ab", stream[cut:])):
                part = self.img_dir / ("Shared.raw.zst.part-" + suffix)
                part.write_bytes(data)
                sums.write(f"{_sha256(part)}  {part.name}\n")
        # Simulate a late download in the same directory at ESP write time.
        dd = self.mock_bin / "dd"
        dd.write_text(dd.read_text().replace("for arg in", f"""
case "$*" in
  *"of={self.esp_part}"*) echo invalid > "{image}.part-ac" ;;
esac
for arg in""", 1))
        r = self._run("--esp-dev", str(self.esp_part), "--macos-dev", str(self.mac_part),
                      "--dir", str(self.img_dir), "--no-identity", "--yes")
        self.assertEqual(r.returncode, 0, r.stderr + r.stdout)
        self.assertTrue((self.img_dir / "Shared.raw.zst.part-ac").exists())
        self.assertEqual(self.mac_part.read_bytes(), self.nxsb.ljust(APFS_BYTES, b"\0"))
        for stage in ["cat", "zstd", "dd"]:
            self.assertIn(f"[stream] {stage}", r.stderr)

    def test_corrupt_zstd_or_layout_digest_rejected(self) -> None:
        (self.img_dir / "layout.json").write_text(
            (self.img_dir / "layout.json").read_text(encoding="utf-8") + " ",
            encoding="utf-8",
        )
        res = self._run(
            "--esp-dev", str(self.esp_part),
            "--macos-dev", str(self.mac_part),
            "--dir", str(self.img_dir),
        )
        self.assertNotEqual(res.returncode, 0)
        self.assertIn("SHA-256 mismatch", res.stderr)

    def test_missing_middle_split_part_rejected(self) -> None:
        whole = (self.img_dir / "Shared.raw.zst").read_bytes()
        whole_sha = hashlib.sha256(whole).hexdigest()
        (self.img_dir / "Shared.raw.zst").unlink()
        half = len(whole) // 2
        pa = self.img_dir / "Shared.raw.zst.part-aa"
        pc = self.img_dir / "Shared.raw.zst.part-ac"
        pa.write_bytes(whole[:half])
        pc.write_bytes(whole[half:])
        (self.img_dir / "Shared.raw.zst.sha256").write_text(
            f"{whole_sha}  Shared.raw.zst\n"
            f"{_sha256(pa)}  Shared.raw.zst.part-aa\n"
            f"{_sha256(pc)}  Shared.raw.zst.part-ac\n",
            encoding="utf-8",
        )
        res = self._run(
            "--esp-dev", str(self.esp_part),
            "--macos-dev", str(self.mac_part),
            "--dir", str(self.img_dir),
        )
        self.assertNotEqual(res.returncode, 0)
        self.assertIn("non-contiguous", res.stderr)

    def test_esp_only_rejects_mismatched_existing_apfs_container(self) -> None:
        bad_nxsb = _make_nxsb(APFS_BYTES, str(uuid.uuid4()), self.layout)
        _build_mock_gpt_disk(self.disk, apfs_nxsb=bad_nxsb)
        res = self._run(
            "--esp-dev", str(self.esp_part),
            "--esp-only",
            "--dir", str(self.img_dir),
            "--yes",
        )
        self.assertNotEqual(res.returncode, 0)
        self.assertIn("APFS container UUID", res.stderr)
        self.assertFalse(self.log_file.exists(), "must not touch EFI when existing APFS UUID mismatches")

    def test_gpt_relabel_requires_explicit_flag(self) -> None:
        _build_mock_gpt_disk(self.disk, esp_name="WRONGNAME", apfs_nxsb=self.nxsb)
        res = self._run(
            "--esp-dev", str(self.esp_part),
            "--macos-dev", str(self.mac_part),
            "--dir", str(self.img_dir),
            "--yes",
        )
        self.assertNotEqual(res.returncode, 0)
        self.assertIn("--relabel-gpt", res.stderr)
        self.assertFalse(self.log_file.exists())

    def test_full_write_and_esp_only_backup_with_yes(self) -> None:
        res = self._run(
            "--esp-dev", str(self.esp_part),
            "--macos-dev", str(self.mac_part),
            "--dir", str(self.img_dir),
            "--no-identity",
            "--yes",
        )
        self.assertEqual(res.returncode, 0, res.stderr + res.stdout)
        self.assertIn("Flashing and read-back verification succeeded", res.stdout)
        ops = self.log_file.read_text(encoding="utf-8")
        self.assertIn(f"of={self.esp_part}", ops)
        self.assertIn(f"of={self.mac_part}", ops)
        self.assertEqual(ops.count("iflag=fullblock"), 2)
        self.assertIn("[stream] dd", res.stderr)
        self.assertNotIn("sgdisk", ops)

        # Now run --esp-only --yes and verify backup is created
        bak = self.root / "efi-bak"
        res2 = self._run(
            "--esp-dev", str(self.esp_part),
            "--esp-only",
            "--no-identity",
            "--backup-dir", str(bak),
            "--dir", str(self.img_dir),
            "--yes",
        )
        self.assertEqual(res2.returncode, 0, res2.stderr + res2.stdout)
        self.assertTrue((bak / "MAC27EFI.backup.img.zst").is_file())

    @unittest.skipUnless(shutil.which("mformat") and shutil.which("mcopy"), "mtools required for FAT32 identity test")
    def test_first_flash_generates_identity_and_esp_only_inherits_it(self) -> None:
        import sys
        sys.path.insert(0, str(ROOT / "tools"))
        import identity as id_mod

        # Build a real 1 GiB FAT32 MAC27EFI.img containing a minimal generic kernel-rw2.macho.adt
        chosen = id_mod.AdtNode(
            props=[
                id_mod.AdtProp("name", b"chosen\0"),
                id_mod.AdtProp("unique-chip-id", b"\x01" + bytes(7)),
                id_mod.AdtProp("nvram-bank-size", struct.pack("<I", 8192)),
                id_mod.AdtProp("nvram-bank-count", struct.pack("<I", 1)),
                id_mod.AdtProp("nvram-current-bank", struct.pack("<I", 0)),
                id_mod.AdtProp("nvram-proxy-data", b"\x00" * 8192),
            ],
            children=[],
        )
        generic_adt = id_mod.serialize_adt(
            id_mod.AdtNode(
                props=[id_mod.AdtProp("name", b"device-tree\0"), id_mod.AdtProp("model", b"Mac17,11\0")],
                children=[chosen],
            )
        )
        fat_raw = self.root / "real_esp.fat"
        adt_tmp = self.root / "kernel-rw2.macho.adt"
        adt_tmp.write_bytes(generic_adt)
        subprocess.run(
            [
                "mformat", "-i", str(fat_raw), "-C", "-F", "-T", str(ESP_BYTES // 512),
                "-c", "8", "-R", "32", "-L", "2048", "-H", "2048",
                "-N", f"0x{self.layout['esp_serial']}", "-v", "MAC27EFI", "::",
            ],
            check=True,
        )
        for d in ("::/EFI", "::/EFI/UniXNU", "::/EFI/UniXNU/Payloads"):
            subprocess.run(["mmd", "-i", str(fat_raw), d], check=True)
        subprocess.run(["mcopy", "-i", str(fat_raw), str(adt_tmp), "::/EFI/UniXNU/Payloads/kernel-rw2.macho.adt"], check=True)
        subprocess.run(["zstd", "-q", "-f", "-1", str(fat_raw), "-o", str(self.img_dir / "MAC27EFI.img.zst")], check=True)
        fat_raw.unlink()
        (self.img_dir / "SHA256SUMS").write_text(
            f"{_sha256(self.img_dir / 'MAC27EFI.img.zst')}  MAC27EFI.img.zst\n"
            f"{_sha256(self.img_dir / 'layout.json')}  layout.json\n",
            encoding="utf-8",
        )

        # 1. First full flash generates a fresh per-device IDENTITY.BIN and patches kernel-rw2.macho.adt
        res1 = self._run(
            "--esp-dev", str(self.esp_part),
            "--macos-dev", str(self.mac_part),
            "--dir", str(self.img_dir),
            "--yes",
        )
        self.assertEqual(res1.returncode, 0, res1.stderr + res1.stdout)
        id1_path = self.root / "id1.bin"
        adt1_path = self.root / "adt1.bin"
        subprocess.run(["mcopy", "-n", "-i", str(self.esp_part), "::/EFI/UniXNU/IDENTITY.BIN", str(id1_path)], check=True)
        subprocess.run(["mcopy", "-n", "-i", str(self.esp_part), "::/EFI/UniXNU/Payloads/kernel-rw2.macho.adt", str(adt1_path)], check=True)
        id1 = id1_path.read_bytes()
        self.assertEqual(len(id1), 64)
        self.assertEqual(id_mod.extract_from_adt(adt1_path.read_bytes()), id1)

        # 2. Subsequent --esp-only update MUST inherit the exact same identity!
        res2 = self._run(
            "--esp-dev", str(self.esp_part),
            "--esp-only",
            "--no-backup",
            "--dir", str(self.img_dir),
            "--yes",
        )
        self.assertEqual(res2.returncode, 0, res2.stderr + res2.stdout)
        self.assertIn("inherit existing tablet identity", res2.stdout)
        id2_path = self.root / "id2.bin"
        adt2_path = self.root / "adt2.bin"
        subprocess.run(["mcopy", "-n", "-i", str(self.esp_part), "::/EFI/UniXNU/IDENTITY.BIN", str(id2_path)], check=True)
        subprocess.run(["mcopy", "-n", "-i", str(self.esp_part), "::/EFI/UniXNU/Payloads/kernel-rw2.macho.adt", str(adt2_path)], check=True)
        self.assertEqual(id2_path.read_bytes(), id1)
        self.assertEqual(id_mod.extract_from_adt(adt2_path.read_bytes()), id1)

        # 3. Legacy tablet upgrade (IDENTITY.BIN absent, only personalized ADT present) STILL recovers id1!
        subprocess.run(["mdel", "-i", str(self.esp_part), "::/EFI/UniXNU/IDENTITY.BIN"], check=True)
        res3 = self._run(
            "--esp-dev", str(self.esp_part),
            "--esp-only",
            "--no-backup",
            "--dir", str(self.img_dir),
            "--yes",
        )
        self.assertEqual(res3.returncode, 0, res3.stderr + res3.stdout)
        self.assertIn("inherit existing tablet identity", res3.stdout)
        for leaked in ("serial=", "mlb=", "rom=", "ecid="):
            self.assertNotIn(leaked, res1.stdout + res2.stdout + res3.stdout)
        id3_path = self.root / "id3.bin"
        subprocess.run(["mcopy", "-n", "-i", str(self.esp_part), "::/EFI/UniXNU/IDENTITY.BIN", str(id3_path)], check=True)
        self.assertEqual(id3_path.read_bytes(), id1)

    def test_cleanup_preserves_work_tmp_when_umount_fails(self) -> None:
        text = SCRIPT.read_text(encoding="utf-8")
        fn = text[text.index("cleanup() {") : text.index("trap cleanup EXIT")]
        tmp = self.root / "umount_guard"
        (tmp / "mnt").mkdir(parents=True)
        harness = (
            'set -eu\nWORK_TMP="$1"\n'
            'findmnt() { return 0; }\n'
            'umount() { echo "umount-failed" >> "$WORK_TMP/trace"; return 1; }\n'
            'rm() { echo "rm-called" >> "$WORK_TMP/trace"; return 0; }\n'
            + fn
            + "\ncleanup\n"
        )
        res = subprocess.run(["bash", "-c", harness, "probe", str(tmp)], capture_output=True, text=True, check=True)
        trace = (tmp / "trace").read_text(encoding="utf-8").splitlines()
        self.assertEqual(trace, ["umount-failed"])
        self.assertIn("preserving", res.stderr)

    def test_strict_gpt_and_esp_only_volume_checks(self) -> None:
        # 1. Missing protective MBR
        _build_mock_gpt_disk(self.disk, apfs_nxsb=self.nxsb)
        with self.disk.open("r+b") as f:
            f.seek(0)
            f.write(bytes(512))
        r = self._run("--esp-dev", str(self.esp_part), "--macos-dev", str(self.mac_part), "--dir", str(self.img_dir), "--no-identity")
        self.assertNotEqual(r.returncode, 0)
        self.assertIn("protective MBR", r.stderr)

        # 2. Missing backup GPT header
        _build_mock_gpt_disk(self.disk, apfs_nxsb=self.nxsb)
        with self.disk.open("r+b") as f:
            f.seek(self.disk.stat().st_size - 512)
            f.write(bytes(512))
        r = self._run("--esp-dev", str(self.esp_part), "--macos-dev", str(self.mac_part), "--dir", str(self.img_dir), "--no-identity")
        self.assertNotEqual(r.returncode, 0)
        self.assertIn("backup GPT", r.stderr)

        # 3. --esp-only rejects mismatched Data volume UUID even when container NXSB UUID matches
        _build_mock_gpt_disk(self.disk, apfs_nxsb=self.nxsb)
        bad_layout = dict(self.layout, data=str(uuid.uuid4()).upper())
        (self.img_dir / "layout.json").write_text(json.dumps(bad_layout, indent=2) + "\n", encoding="utf-8")
        (self.img_dir / "SHA256SUMS").write_text(
            f"{_sha256(self.img_dir / 'MAC27EFI.img.zst')}  MAC27EFI.img.zst\n"
            f"{_sha256(self.img_dir / 'layout.json')}  layout.json\n",
            encoding="utf-8",
        )
        r = self._run("--esp-dev", str(self.esp_part), "--esp-only", "--dir", str(self.img_dir), "--no-identity")
        self.assertNotEqual(r.returncode, 0)
        self.assertIn("volume 'data' UUID", r.stderr)

        # 4. --esp-only rejects incompatible OS build
        bad_build = dict(self.layout, build="26C62")
        (self.img_dir / "layout.json").write_text(json.dumps(bad_build, indent=2) + "\n", encoding="utf-8")
        (self.img_dir / "SHA256SUMS").write_text(
            f"{_sha256(self.img_dir / 'MAC27EFI.img.zst')}  MAC27EFI.img.zst\n"
            f"{_sha256(self.img_dir / 'layout.json')}  layout.json\n",
            encoding="utf-8",
        )
        r = self._run("--esp-dev", str(self.esp_part), "--esp-only", "--dir", str(self.img_dir), "--no-identity")
        self.assertNotEqual(r.returncode, 0)
        self.assertIn("26C62", r.stderr)

    @unittest.skipUnless(shutil.which("mformat") and shutil.which("mcopy"), "mtools required for FAT32 identity guards")
    def test_identity_conflict_partial_missing_adt_and_prepersonalized(self) -> None:
        import sys
        sys.path.insert(0, str(ROOT / "tools"))
        import identity as id_mod

        def mk_adt(ecid_u64: int = 1) -> bytes:
            chosen = id_mod.AdtNode(
                props=[
                    id_mod.AdtProp("name", b"chosen\0"),
                    id_mod.AdtProp("unique-chip-id", struct.pack("<Q", ecid_u64)),
                    id_mod.AdtProp("nvram-bank-size", struct.pack("<I", 8192)),
                    id_mod.AdtProp("nvram-bank-count", struct.pack("<I", 1)),
                    id_mod.AdtProp("nvram-current-bank", struct.pack("<I", 0)),
                    id_mod.AdtProp("nvram-proxy-data", b"\x00" * 8192),
                ],
                children=[],
            )
            return id_mod.serialize_adt(
                id_mod.AdtNode(
                    props=[id_mod.AdtProp("name", b"device-tree\0"), id_mod.AdtProp("model", b"Mac17,11\0")],
                    children=[chosen],
                )
            )

        def fmt_esp(path: Path) -> None:
            path.unlink(missing_ok=True)
            subprocess.run(
                [
                    "mformat", "-i", str(path), "-C", "-F", "-T", str(ESP_BYTES // 512),
                    "-c", "8", "-R", "32", "-L", "2048", "-H", "2048",
                    "-N", f"0x{self.layout['esp_serial']}", "-v", "MAC27EFI", "::",
                ],
                check=True,
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
            )
            for d in ("::/EFI", "::/EFI/UniXNU", "::/EFI/UniXNU/Payloads"):
                subprocess.run(["mmd", "-i", str(path), d], check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)

        def put_fat(path: Path, rel: str, data: bytes) -> None:
            tmp = self.root / "blob.tmp"
            tmp.write_bytes(data)
            subprocess.run(["mcopy", "-o", "-i", str(path), str(tmp), "::/" + rel], check=True)

        # 1. Existing ESP with non-placeholder ECID only -> must refuse silent regeneration
        fmt_esp(self.esp_part)
        put_fat(self.esp_part, "EFI/UniXNU/Payloads/kernel-rw2.macho.adt", mk_adt(41))
        r = self._run("--esp-dev", str(self.esp_part), "--esp-only", "--dir", str(self.img_dir))
        self.assertNotEqual(r.returncode, 0)
        self.assertIn("partial identity", r.stderr)

        # 2. Existing ESP with corrupt IDENTITY.BIN -> must refuse
        put_fat(self.esp_part, "EFI/UniXNU/IDENTITY.BIN", bytes(64))
        r = self._run("--esp-dev", str(self.esp_part), "--esp-only", "--dir", str(self.img_dir))
        self.assertNotEqual(r.returncode, 0)
        self.assertIn("corrupt", r.stderr)

        # 3. Existing ESP with conflicting IDENTITY.BIN vs personalized ADT -> must refuse
        prof_a = id_mod.generate(ecid=struct.pack("<Q", 41))
        prof_b = id_mod.generate(ecid=struct.pack("<Q", 42))
        put_fat(self.esp_part, "EFI/UniXNU/Payloads/kernel-rw2.macho.adt", id_mod.personalize_adt(mk_adt(1), prof_a))
        put_fat(self.esp_part, "EFI/UniXNU/IDENTITY.BIN", prof_b)
        r = self._run("--esp-dev", str(self.esp_part), "--esp-only", "--dir", str(self.img_dir))
        self.assertNotEqual(r.returncode, 0)
        self.assertIn("conflicts", r.stderr)

        # 4. Existing ESP with personalized kernel-d32.macho.adt only (no IDENTITY.BIN) -> inherits cleanly
        fmt_esp(self.esp_part)
        put_fat(self.esp_part, "EFI/UniXNU/Payloads/kernel-d32.macho.adt", id_mod.personalize_adt(mk_adt(1), prof_a))
        r = self._run("--esp-dev", str(self.esp_part), "--esp-only", "--dir", str(self.img_dir))
        self.assertEqual(r.returncode, 0, r.stderr + r.stdout)
        self.assertIn("inherit existing tablet identity", r.stdout)
        self.assertIn(f"fp={id_mod.fingerprint(prof_a)}", r.stdout)

        # 5. Missing ADT inside input MAC27EFI.img -> must refuse BEFORE writing disk
        fmt_esp(self.esp_part)
        in_fat = self.root / "in_noadt.fat"
        fmt_esp(in_fat)
        put_fat(in_fat, "EFI/UniXNU/Payloads/kernel-rw2.macho", b"dummy")
        subprocess.run(["zstd", "-q", "-f", "-1", str(in_fat), "-o", str(self.img_dir / "MAC27EFI.img.zst")], check=True)
        (self.img_dir / "SHA256SUMS").write_text(
            f"{_sha256(self.img_dir / 'MAC27EFI.img.zst')}  MAC27EFI.img.zst\n"
            f"{_sha256(self.img_dir / 'layout.json')}  layout.json\n",
            encoding="utf-8",
        )
        r = self._run("--esp-dev", str(self.esp_part), "--esp-only", "--no-backup", "--dir", str(self.img_dir), "--yes")
        self.assertNotEqual(r.returncode, 0)
        self.assertIn("no kernel ADT found", r.stderr)
        self.assertFalse(self.log_file.exists(), "must not write ESP when input image has no ADT")

        # 6. Pre-personalized input image preserves template identity & internal SHA256SUMS
        in_pre = self.root / "in_pre.fat"
        fmt_esp(in_pre)
        adt_pre = id_mod.personalize_adt(mk_adt(1), prof_a)
        put_fat(in_pre, "EFI/UniXNU/Payloads/kernel-rw2.macho.adt", adt_pre)
        put_fat(in_pre, "EFI/UniXNU/IDENTITY.BIN", prof_a)
        put_fat(in_pre, "SHA256SUMS", f"{hashlib.sha256(adt_pre).hexdigest()}  EFI/UniXNU/Payloads/kernel-rw2.macho.adt\n".encode())
        subprocess.run(["zstd", "-q", "-f", "-1", str(in_pre), "-o", str(self.img_dir / "MAC27EFI.img.zst")], check=True)
        (self.img_dir / "SHA256SUMS").write_text(
            f"{_sha256(self.img_dir / 'MAC27EFI.img.zst')}  MAC27EFI.img.zst\n"
            f"{_sha256(self.img_dir / 'layout.json')}  layout.json\n",
            encoding="utf-8",
        )
        r = self._run("--esp-dev", str(self.esp_part), "--esp-only", "--no-backup", "--dir", str(self.img_dir), "--yes")
        self.assertEqual(r.returncode, 0, r.stderr + r.stdout)
        self.assertIn("preserve pre-personalized input ESP identity", r.stdout)
        got_id = subprocess.check_output(["mcopy", "-i", str(self.esp_part), "::/EFI/UniXNU/IDENTITY.BIN", "-"])
        self.assertEqual(got_id, prof_a)

    def _build_custom_gpt_disk(
        self,
        disk_path: Path,
        total_sectors: int,
        parts: list[tuple[int, bytes, int, int, str]],
    ) -> None:
        end_lba = total_sectors - 1
        disk_id = uuid.uuid4().bytes_le
        entries = bytearray(128 * 128)
        for slot, ptype, lo, hi, name in parts:
            struct.pack_into(
                "<16s16sQQ8x72s",
                entries,
                128 * (slot - 1),
                ptype,
                uuid.uuid4().bytes_le,
                lo,
                hi,
                name.encode("utf-16le"),
            )
        arr_crc = zlib.crc32(entries) & 0xFFFFFFFF
        with disk_path.open("wb") as f:
            f.truncate(total_sectors * 512)
            mbr = bytearray(512)
            mbr[450], mbr[454], mbr[510:512] = 0xEE, 1, b"\x55\xaa"
            f.seek(0)
            f.write(mbr)
            for cur, alt, tbl in ((1, end_lba, 2), (end_lba, 1, end_lba - 32)):
                hdr = bytearray(512)
                struct.pack_into(
                    "<8sII8xQQQQ16sQIII",
                    hdr,
                    0,
                    b"EFI PART",
                    0x00010000,
                    92,
                    cur,
                    alt,
                    34,
                    end_lba - 33,
                    disk_id,
                    tbl,
                    128,
                    128,
                    arr_crc,
                )
                struct.pack_into("<I", hdr, 16, zlib.crc32(hdr[:92]) & 0xFFFFFFFF)
                f.seek(cur * 512)
                f.write(hdr)
                f.seek(tbl * 512)
                f.write(entries)

    def _install_auto_partition_sgdisk(self) -> None:
        """Mock sgdisk that actually applies -n/-t/-c to the GPT disk file and creates mock partition files."""
        self._write_tool(
            "sgdisk",
            f"""
echo "sgdisk $*" >> "{self.log_file}"
python3 - "$@" <<'PY'
import pathlib, struct, sys, uuid, zlib
args = sys.argv[1:]
disk = pathlib.Path(args[-1])
ESP_TYPE = uuid.UUID("C12A7328-F81F-11D2-BA4B-00A0C93EC93B").bytes_le
APFS_TYPE = uuid.UUID("7C3457EF-0000-11AA-AA11-00306543ECAC").bytes_le
type_map = {{"ef00": ESP_TYPE, "af0a": APFS_TYPE}}
specs = {{}}
i = 0
while i < len(args) - 1:
    flag = args[i]
    val = args[i + 1]
    if flag == "-n":
        slot_s, lo_s, hi_s = val.split(":")
        specs.setdefault(int(slot_s), {{}}).update(lo=int(lo_s), hi=int(hi_s))
    elif flag == "-t":
        slot_s, tcode = val.split(":")
        specs.setdefault(int(slot_s), {{}})["ptype"] = type_map[tcode.lower()]
    elif flag == "-c":
        slot_s, name = val.split(":", 1)
        specs.setdefault(int(slot_s), {{}})["name"] = name
    i += 2

dsize = disk.stat().st_size
end_lba = dsize // 512 - 1
with disk.open("r+b") as f:
    f.seek(512)
    ph = bytearray(f.read(512))
    _, _, _, _, disk_guid, tbl_lba, cnt, stride, _ = struct.unpack_from("<QQQQ16sQIII", ph, 24)
    f.seek(tbl_lba * 512)
    entries = bytearray(f.read(cnt * stride))
    for slot, s in specs.items():
        struct.pack_into(
            "<16s16sQQ8x72s",
            entries,
            (slot - 1) * 128,
            s["ptype"],
            uuid.uuid4().bytes_le,
            s["lo"],
            s["hi"],
            s["name"].encode("utf-16le"),
        )
        pfile = pathlib.Path(f"{{disk}}p{{slot}}")
        with pfile.open("wb") as pf:
            pf.truncate((s["hi"] - s["lo"] + 1) * 512)
    arr_crc = zlib.crc32(entries) & 0xFFFFFFFF
    for cur, alt, tbl in ((1, end_lba, 2), (end_lba, 1, end_lba - 32)):
        hdr = bytearray(512)
        struct.pack_into(
            "<8sII8xQQQQ16sQIII",
            hdr,
            0,
            b"EFI PART",
            0x00010000,
            92,
            cur,
            alt,
            34,
            end_lba - 33,
            disk_guid,
            tbl,
            cnt,
            stride,
            arr_crc,
        )
        struct.pack_into("<I", hdr, 16, zlib.crc32(hdr[:92]) & 0xFFFFFFFF)
        f.seek(cur * 512)
        f.write(hdr)
        f.seek(tbl * 512)
        f.write(entries)
PY
""",
        )

    def test_auto_partition_requires_disk_and_gap_choice(self) -> None:
        gap = (ESP_BYTES + APFS_BYTES) // 512
        p_lo = 2048 + gap
        other = self.root / "sda"
        for disk in (self.disk, other):
            self._build_custom_gpt_disk(disk, p_lo + 4096 + gap, [
                (1, uuid.uuid4().bytes_le, p_lo, p_lo + 2047, "existing"),
            ])
        env = {"GK3_FLASH_SCAN_DISKS": f"{other},{self.disk}"}
        for inputs in ("", "2\n"):
            with self.subTest(inputs=inputs):
                result = self._run("-i", "--no-identity", extra_env=env,
                                   input_text=f"1\n{self.img_dir}\n{inputs}\nyes\n")
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertIn("No changes made", result.stdout)
                self.assertNotIn("Starting READ-ONLY PREFLIGHT", result.stdout)
                self.assertFalse(self.log_file.exists())

    def test_auto_partition_rejects_hybrid_and_changed_existing_entry(self) -> None:
        gap = (ESP_BYTES + APFS_BYTES) // 512
        self._build_custom_gpt_disk(self.disk, gap + 6144, [
            (1, uuid.uuid4().bytes_le, 2048 + gap, 4095 + gap, "Windows"),
        ])
        args = ("--auto-partition", "--disk", str(self.disk), "--dir", str(self.img_dir), "--no-identity", "--yes")
        with self.disk.open("r+b") as f:
            f.seek(466)
            f.write(b"\x07")
        hybrid = self._run(*args)
        self.assertNotEqual(hybrid.returncode, 0)
        self.assertIn("hybrid MBR", hybrid.stderr)
        self.assertFalse(self.log_file.exists())
        with self.disk.open("r+b") as f:
            f.seek(466)
            f.write(b"\0")
        self._install_auto_partition_sgdisk()
        # Change a pre-existing attribute, recomputing valid CRCs on both tables.
        tool = self.mock_bin / "sgdisk"
        tool.write_text(tool.read_text().replace("    arr_crc =", "    entries[48] ^= 1\n    arr_crc ="))
        changed = self._run(*args)
        self.assertNotEqual(changed.returncode, 0)
        self.assertIn("unexpected change to other GPT entries", changed.stderr)
        self.assertNotIn("dd_write", self.log_file.read_text())

    def test_auto_partition_start_middle_tail_and_write(self) -> None:
        win_type = uuid.UUID("EBD0A0A2-B9E5-4433-87C0-68B6B72699C7").bytes_le
        lin_type = uuid.UUID("0FC63DAF-8483-4772-8E79-3D69D8477DE4").bytes_le
        esp_secs = ESP_BYTES // 512       # 2,097,152 (1 GiB)
        apfs_secs = APFS_BYTES // 512     # 8,192 (4 MiB)
        gap_secs = esp_secs + apfs_secs + 4096
        part_secs = 16384                 # 8 MiB mock Win/Linux parts

        # 1. Start gap (before p1 Win, p2 Linux)
        self._build_custom_gpt_disk(
            self.disk,
            2048 + gap_secs + 2 * part_secs + 2048,
            [
                (1, win_type, 2048 + gap_secs, 2048 + gap_secs + part_secs - 1, "WinC"),
                (2, lin_type, 2048 + gap_secs + part_secs, 2048 + gap_secs + 2 * part_secs - 1, "Linux"),
            ],
        )
        r_start = self._run("--auto-partition", "--disk", str(self.disk), "--dir", str(self.img_dir), "--no-identity")
        self.assertEqual(r_start.returncode, 0, r_start.stderr + r_start.stdout)
        self.assertIn("start (before p1 'WinC')", r_start.stdout)
        self.assertIn("LBA 2048..", r_start.stdout)
        self.assertIn("auto-grow APFS in place", r_start.stdout)
        self.assertFalse(self.log_file.exists(), "dry-run must never invoke sgdisk or dd")

        # 2. Middle gap (between p1 Win and p2 Linux) + actual --yes write
        self._install_auto_partition_sgdisk()
        mid_lo = 2048 + part_secs
        # Exact fit exercises the non-growing write on our synthetic NXSB.
        p2_lo = mid_lo + esp_secs + apfs_secs
        self._build_custom_gpt_disk(
            self.disk,
            p2_lo + part_secs + 2048,
            [
                (1, win_type, 2048, mid_lo - 1, "WinC"),
                (2, lin_type, p2_lo, p2_lo + part_secs - 1, "Linux"),
            ],
        )
        r_mid = self._run("--auto-partition", "--disk", str(self.disk), "--dir", str(self.img_dir), "--no-identity", "--yes")
        self.assertEqual(r_mid.returncode, 0, r_mid.stderr + r_mid.stdout)
        self.assertIn("middle (between p1 and p2)", r_mid.stdout)
        self.assertNotIn("auto-grow APFS in place", r_mid.stdout)
        self.assertIn("Flashing and read-back verification succeeded", r_mid.stdout)
        self.assertTrue((self.root / "nvme0n1p3").is_file())
        self.assertTrue((self.root / "nvme0n1p4").is_file())

        # 3. Tail gap (after p1 Win, p2 Linux)
        self.log_file.unlink(missing_ok=True)
        self._build_custom_gpt_disk(
            self.disk,
            2048 + 2 * part_secs + gap_secs + 2048,
            [
                (1, win_type, 2048, 2048 + part_secs - 1, "WinC"),
                (2, lin_type, 2048 + part_secs, 2048 + 2 * part_secs - 1, "Linux"),
            ],
        )
        r_tail = self._run("--auto-partition", "--disk", str(self.disk), "--dir", str(self.img_dir), "--no-identity")
        self.assertEqual(r_tail.returncode, 0, r_tail.stderr + r_tail.stdout)
        self.assertIn("tail (after p2 'Linux')", r_tail.stdout)

    def test_default_uses_selected_gap_and_respects_max_gib(self) -> None:
        gib = 1 << 30
        sectors = gib // 512
        win = uuid.UUID("EBD0A0A2-B9E5-4433-87C0-68B6B72699C7").bytes_le
        linux = uuid.UUID("0FC63DAF-8483-4772-8E79-3D69D8477DE4").bytes_le
        self._build_custom_gpt_disk(self.disk, sectors * 104, [
            (1, win, 2048, sectors * 2 - 1, "Windows"),
            (2, linux, sectors * 102, sectors * 104 - 2049, "Linux"),
        ])
        args = ("--auto-partition", "--disk", str(self.disk), "--dir", str(self.img_dir), "--no-identity")
        for options, size in (((), 99), (("--expand-tail",), 99), (("--max-gib", "64"), 64)):
            result = self._run(*args, *options)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertIn(f"auto-grow APFS in place to {size}.00 GiB", result.stdout)
        self.assertFalse(self.log_file.exists())

    def test_auto_partition_multi_gap_selection_and_guards(self) -> None:
        win_type = uuid.UUID("EBD0A0A2-B9E5-4433-87C0-68B6B72699C7").bytes_le
        lin_type = uuid.UUID("0FC63DAF-8483-4772-8E79-3D69D8477DE4").bytes_le
        gap_secs = (ESP_BYTES + APFS_BYTES) // 512 + 4096
        part_secs = 16384

        # Two qualifying gaps: gap 1 in middle, gap 2 at tail
        p1_lo = 2048
        p1_hi = p1_lo + part_secs - 1
        p2_lo = p1_hi + 1 + gap_secs
        p2_hi = p2_lo + part_secs - 1
        total_secs = p2_hi + 1 + gap_secs + 2048
        self._build_custom_gpt_disk(
            self.disk,
            total_secs,
            [(1, win_type, p1_lo, p1_hi, "WinC"), (2, lin_type, p2_lo, p2_hi, "Linux")],
        )

        # Ambiguous without --gap
        r_amb = self._run("--auto-partition", "--disk", str(self.disk), "--dir", str(self.img_dir), "--no-identity")
        self.assertNotEqual(r_amb.returncode, 0)
        self.assertIn("--gap 1", r_amb.stderr)
        self.assertIn("--gap 2", r_amb.stderr)

        # Out-of-range --gap
        r_oob = self._run("--auto-partition", "--disk", str(self.disk), "--gap", "9", "--dir", str(self.img_dir), "--no-identity")
        self.assertNotEqual(r_oob.returncode, 0)
        self.assertIn("out of range", r_oob.stderr)

        # Explicit --gap 2 selects tail
        r_g2 = self._run("--auto-partition", "--disk", str(self.disk), "--gap", "2", "--dir", str(self.img_dir), "--no-identity")
        self.assertEqual(r_g2.returncode, 0, r_g2.stderr + r_g2.stdout)
        self.assertIn("#2/2", r_g2.stdout)
        self.assertIn("tail (after p2 'Linux')", r_g2.stdout)

        # Existing MAC27EFI/macOS refused
        _build_mock_gpt_disk(self.disk, apfs_nxsb=self.nxsb)
        r_dup = self._run("--auto-partition", "--disk", str(self.disk), "--dir", str(self.img_dir), "--no-identity")
        self.assertNotEqual(r_dup.returncode, 0)
        self.assertIn("already present", r_dup.stderr)

        # 31 existing partitions + 2 > 32 refused
        many = [(i, lin_type, 2048 + (i - 1) * 2048, 2048 + i * 2048 - 1, f"P{i}") for i in range(1, 32)]
        self._build_custom_gpt_disk(self.disk, 2048 + 31 * 2048 + gap_secs + 2048, many)
        r_32 = self._run("--auto-partition", "--disk", str(self.disk), "--dir", str(self.img_dir), "--no-identity")
        self.assertNotEqual(r_32.returncode, 0)
        self.assertIn("limit is 32", r_32.stderr)

        # CLI conflicts
        self.assertEqual(self._run("--auto-partition", "--dir", str(self.img_dir)).returncode, 2)
        self.assertEqual(
            self._run("--auto-partition", "--disk", str(self.disk), "--esp-dev", str(self.esp_part), "--dir", str(self.img_dir)).returncode,
            2,
        )
        self.assertEqual(
            self._run("--disk", str(self.disk), "--esp-dev", str(self.esp_part), "--macos-dev", str(self.mac_part), "--dir", str(self.img_dir)).returncode,
            2,
        )

    def test_bilingual_locale_auto_and_lang_override(self) -> None:
        # 1. LC_ALL=zh_CN.UTF-8 auto-selects Chinese
        r_zh_help = self._run("--help", extra_env={"LC_ALL": "zh_CN.UTF-8", "LANG": "zh_CN.UTF-8"})
        self.assertEqual(r_zh_help.returncode, 0)
        self.assertIn("默认运行在【只读预检模式】", r_zh_help.stdout)

        r_zh_pre = self._run(
            "--esp-dev", str(self.esp_part),
            "--macos-dev", str(self.mac_part),
            "--dir", str(self.img_dir),
            "--no-identity",
            extra_env={"LC_ALL": "zh_CN.UTF-8", "LANG": "zh_CN.UTF-8"},
        )
        self.assertEqual(r_zh_pre.returncode, 0, r_zh_pre.stderr + r_zh_pre.stdout)
        self.assertIn("只读预检已通过", r_zh_pre.stdout)

        # 2. --lang en overrides Chinese locale
        r_en_ovr = self._run(
            "--esp-dev", str(self.esp_part),
            "--macos-dev", str(self.mac_part),
            "--dir", str(self.img_dir),
            "--no-identity",
            "--lang", "en",
            extra_env={"LC_ALL": "zh_CN.UTF-8", "LANG": "zh_CN.UTF-8"},
        )
        self.assertEqual(r_en_ovr.returncode, 0, r_en_ovr.stderr + r_en_ovr.stdout)
        self.assertIn("Read-only check passed", r_en_ovr.stdout)

        # 3. --lang zh overrides C locale
        r_zh_ovr = self._run("--lang", "zh", "--help")
        self.assertEqual(r_zh_ovr.returncode, 0)
        self.assertIn("未分配空闲空间", r_zh_ovr.stdout)


if __name__ == "__main__":
    unittest.main()
