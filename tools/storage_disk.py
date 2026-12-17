"""Build a disposable read-only NVMe fixture. Only regular files, no device nodes."""

import hashlib
import os
import re
import struct
import sys
import tempfile
import tomllib
import uuid
import zlib
from pathlib import Path

from d30 import digest, require
from stack import U, X, run

C = X / "gaokun3"
D = C / "storage"
PROFILE = tomllib.loads((U / "profiles/os/macos-27.3-26C5035r/profile.toml").read_text())
APP = C / "ipsw/26C5035r/141-22106-021.dmg"
APP_HASH = PROFILE["root"]["app_image_sha256"]
APFS = uuid.UUID("7c3457ef-0000-11aa-aa11-00306543ecac")
SIZE = 160 * 1024**2
OS_HASH = PROFILE["root"]["os_image_sha256"]
FIRST = 2048
CASES = ("system", "app", "bad-gpt", "bad-nx", "bad-type")


def fetch():
    from rebuild import Z

    if not APP.exists():
        run(
            U / "unixnu",
            "ipsw",
            "fetch",
            "Cryptex1,AppOS",
            "-D",
            Z,
            "--out",
            C,
            cwd=U,
            env={**os.environ, "UNIXNU_IPSW_JOBS": "6"},
        )
    require(APP.is_file() and not APP.is_symlink() and digest(APP) == APP_HASH, "AppOS digest")
    return APP


def layout(case, length, last, cache_bytes=0):
    require(case in CASES, "case")
    require(length % 4096 == 0 and length > 4096 and last <= 0xFFFFFFFF, "geometry")
    end = FIRST + length // 512 - 1
    require(end <= last - 33, "APFS extent")
    mbr = bytearray(512)
    mbr[446:462] = struct.pack("<B3sB3sII", 0, b"\0\2\0", 0xEE, b"\xff" * 3, 1, last)
    mbr[510:] = b"\x55\xaa"
    entries = bytearray(128 * 128)
    name = "GK3-System" if case == "system" else "GK3-App"
    part = bytearray(APFS.bytes_le)
    if case == "bad-type":
        part[-1] ^= 1
    struct.pack_into(
        "<16s16sQQQ72s",
        entries,
        0,
        bytes(part),
        uuid.uuid5(APFS, "app").bytes_le,
        FIRST,
        end,
        0,
        name.encode("utf-16le"),
    )

    if cache_bytes:
        require(
            case == "system" and cache_bytes % 4096 == 0 and end + cache_bytes // 512 <= last - 33,
            "SystemOS geometry",
        )
        struct.pack_into(
            "<16s16sQQQ72s",
            entries,
            128,
            APFS.bytes_le,
            uuid.uuid5(APFS, "SystemOS").bytes_le,
            end + 1,
            end + cache_bytes // 512,
            0,
            "GK3-SystemOS".encode("utf-16le"),
        )

    def header(here, other, table):
        b = bytearray(512)
        struct.pack_into(
            "<8sIIIIQQQQ16sQIII",
            b,
            0,
            b"EFI PART",
            65536,
            92,
            0,
            0,
            here,
            other,
            34,
            last - 33,
            uuid.uuid5(APFS, "disk").bytes_le,
            table,
            128,
            128,
            zlib.crc32(entries),
        )
        struct.pack_into("<I", b, 16, zlib.crc32(b[:92]))
        return bytes(b)

    front = header(1, last, 2)
    back = header(last, 1, last - 32)
    if case == "bad-gpt":
        entries[75] ^= 1
    return mbr + front + entries, entries + back


def system(cache=False):
    """Use UniXNU's standard Apple disk reader. Never mount or change the volume."""
    sys.path.insert(0, str(U / "scripts"))
    from types import SimpleNamespace

    from unixnu.ipsw import Ipsw
    from unixnu.udif import Image

    raw = APP.parent / ("SystemOS.raw.dmg" if cache else "OS.raw.dmg")
    plain = APP.parent / ("141-22145-021.dmg" if cache else "141-22233-021.dmg")
    for path in (raw, plain):
        if (
            path.is_file()
            and not path.is_symlink()
            and digest(path) == (PROFILE["root"]["systemos_image_sha256"] if cache else OS_HASH)
        ):
            return Image(path)
    if not plain.is_file():
        reader = Ipsw(SimpleNamespace(board=PROFILE, out_root=C), spec=PROFILE["ipsw"]["url"])
        plain = reader.disk_image("Cryptex1,SystemOS" if cache else "OS")
    require(plain.is_file() and not plain.is_symlink(), "missing OS image")
    # A container inside a UDIF is checked after conversion, before QEMU can start.
    return Image(plain)


def create(work, case, cache=False):
    image = work / "fixture.raw"
    if case == "system":
        source = system()
        length = source.size
        blocks = source.blocks()
        expected = OS_HASH
    else:
        data = fetch().read_bytes()
        length = len(data)
        blocks = (data,)
        expected = APP_HASH
    second = system(True) if cache else None
    extra = second.size if second else 0
    size = max(SIZE, length + extra + 2 * 1024**2)
    front, back = layout(case, length, size // 512 - 1, extra)
    h = hashlib.sha256()
    with tempfile.TemporaryDirectory(dir=work) as tmp:
        staged = Path(tmp) / "fixture.raw"
        with staged.open("x+b") as f:
            f.truncate(size)
            f.write(front)
            f.seek(FIRST * 512)
            for block in blocks:
                f.write(block)
                h.update(block)
            require(
                f.tell() == FIRST * 512 + length and h.hexdigest() == expected,
                "raw volume identity",
            )
            if second:
                digest2 = hashlib.sha256()
                for block in second.blocks():
                    digest2.update(block)
                    f.write(block)
                require(
                    f.tell() == FIRST * 512 + length + extra
                    and digest2.hexdigest() == PROFILE["root"]["systemos_image_sha256"],
                    "SystemOS digest",
                )
                f.seek(FIRST * 512 + length + 32)
                require(f.read(4) == b"NXSB", "SystemOS not APFS")
            f.seek(FIRST * 512 + 32)
            require(f.read(4) == b"NXSB", "not APFS")
            if case == "bad-nx":
                f.seek(FIRST * 512 + 128)
                b = f.read(1)
                f.seek(-1, 1)
                f.write(bytes([b[0] ^ 1]))
            f.seek(size - len(back))
            f.write(back)
        staged.chmod(0o400)
        staged.replace(image)
    return image


def trace(work):
    events = work / "trace-events"
    events.write_text("""smmuv3_translate_success
smmuv3_translate_abort
smmuv3_translate_bypass
smmuv3_cmdq_opcode
smmuv3_propagate_event
pci_nvme_io_cmd
pci_nvme_read
pci_nvme_write
pci_nvme_flush_ns
""")
    log = work / "dma.log"
    log.unlink(missing_ok=True)
    return ["-trace", f"events={events},file={log}"]


def audit_trace(work, txt):
    # Cross-check each translated address and its access flags against the
    # driver's independently logged physical buffer. Firmware I/O comes first.
    m = re.search(r"GK3Storage: SMMUv3 sid=20 cr0=d cons=4 iova=90000000 pa=([a-fA-F0-9]+)", txt)
    require(m, "missing SMMUv3 setup")
    base = int(m[1], 16)
    require(base and base % 16384 == 0 and base != 0x90000000, "invalid physical base")
    log = work / "dma.log"
    ops = []
    perms = {}
    translates = fw = nvme = 0
    with log.open() as src:
        for line in src:
            if line.startswith("smmuv3_cmdq_opcode "):
                ops.append(line.strip().split()[-1])
            elif line.startswith("smmuv3_translate_success "):
                m = re.search(
                    r"sid=0x20 iova=0x([a-f0-9]+) translated=0x([a-f0-9]+) perm=0x([0-9a-f]+) stage=1\b",
                    line,
                )
                require(m, "unexpected SMMU transaction")
                io, pa, perm = (int(n, 16) for n in m.groups())
                offset = io - 0x90000000
                require(0 <= offset < 13 * 4096 and base + offset == pa, "DMA outside queue pages")
                page = offset // 4096
                require(perm == (1 if page in (0, 3) else 3), "wrong DMA permissions")
                perms[page] = perm
                translates += 1
            elif line.startswith("pci_nvme_io_cmd "):
                require(" opc 0x2 " in line, "NVMe non-read operation")
                if ops:
                    nvme += 1
                else:
                    fw += 1
            elif line.startswith(
                (
                    "smmuv3_translate_abort",
                    "smmuv3_propagate_event",
                    "smmuv3_translate_bypass",
                    "pci_nvme_write",
                    "pci_nvme_flush_ns",
                )
            ):
                raise ValueError("unexpected event " + line.strip())
    require(
        ops
        == ["SMMU_CMD_CFGI_STE_RANGE", "SMMU_CMD_SYNC", "SMMU_CMD_TLBI_NSNH_ALL", "SMMU_CMD_SYNC"],
        "SMMU command sequence",
    )
    require(set(perms) >= set(range(5)) and nvme >= 34, "insufficient DMA evidence")
    return {
        "sid": "0x20",
        "commands": ops,
        "page_permissions": {str(k): v for k, v in sorted(perms.items())},
        "firmware_reads": fw,
        "xnu_nvme_reads": nvme,
        "nvme_writes": 0,
        "translations": translates,
        "trace_sha256": digest(log),
    }


def policy_disk(work, case):
    import json
    import subprocess as sp

    baseline = work.parent / "storage-system-7"
    original = baseline / "fixture.raw"
    record = json.loads((baseline / "result.json").read_text())
    require(
        record["case"] == "system" and record["raw_volume_sha256"] == OS_HASH,
        "missing system sample",
    )
    if not original.exists():
        original = create(baseline, "system")
    require(
        original.is_file()
        and not original.is_symlink()
        and digest(original) == record["disk_sha256"],
        "system fixture changed",
    )
    if case != "bad-block":
        return original
    # Make a private APFS clone, change the last byte of the NX superblock's
    # padding and refresh only its Fletcher checksum. VerifiedRoot must reject it.
    with tempfile.TemporaryDirectory(dir=work) as temp:
        copy = Path(temp) / "corrupt.raw"
        sp.run(["cp", "-c", original, copy], check=True)
        copy.chmod(0o600)
        with copy.open("r+b") as f:
            f.seek(FIRST * 512)
            b = bytearray(f.read(4096))
            b[4095] ^= 1
            a = c = 0
            for (v,) in struct.iter_unpack("<I", b[8:]):
                a += v
                c += a
            mod = 0xFFFFFFFF
            lo = mod - (a + c) % mod
            struct.pack_into("<II", b, 0, lo, mod - (a + lo) % mod)
            f.seek(FIRST * 512)
            f.write(b)
        copy.chmod(0o400)
        copy.replace(work / "corrupt.raw")
    return work / "corrupt.raw"
