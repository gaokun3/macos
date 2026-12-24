"""Generate a bounded read verification table from the pinned 26C5035r images."""

import hashlib
import json
import struct
import tomllib
import uuid

from d30 import require
from stack import U, X

# Same normalized device LBAs confirmed from p12. The DMGs end before the
# partition padding. Precompute one digest per 128 KiB, never hash the padding.
PARTS = (
    (
        6,
        734652416,
        33554432,
        3538432,
        "bc7f75c9-4409-4704-829e-a929708bf65c",
        "os",
        "141-22233-021",
    ),
    (
        7,
        768206848,
        8388608,
        712192,
        "ccb2a5e5-667c-432e-8a1b-c35b81837035",
        "systemos",
        "141-22145-021",
    ),
    (
        8,
        776595456,
        524288,
        13312,
        "e8473b90-07cb-4639-b22c-110d83ae57f4",
        "app",
        "141-22106-021",
    ),
)
LEGACY_DATA_UUID = "E7B1C4A2-8280-4A01-9D3E-6A0C00160001"


def data_uuid():
    """Data volume UUID for 26C62 release builds; derived from layout.json when active."""
    import release_apfs as release
    return release.DATA if release.ACTIVE else LEGACY_DATA_UUID


DATA_UUID = data_uuid()  # backwards-compatible name for callers importing at module load
BASE = X / "gaokun3/ipsw/26C5035r"
DIR = X / "native"
CHUNK = 131072


def build():
    import release_apfs as release
    if release.ACTIVE:
        from shared_apfs import build as shared_build
        return shared_build(DIR, tomllib.loads((U / "profiles/os/macos-27.3-26C62/profile.toml").read_text())["root"])

    cfg = tomllib.loads(
        (U / "profiles/os/macos-27.3-26C5035r/profile.toml").read_text()
    )["root"]
    DIR.mkdir(exist_ok=True)
    header = [
        "#pragma once",
        "namespace GkImages {",
        "struct Image {unsigned index; uint64_t first,sectors,length,position; const char *uuid; uint8_t guid[16],digest[48];};",
        "constexpr Image volumes[]={",
    ]
    data = bytearray()
    report = []
    for index, lba, n, blocks, part, key, name in PARTS:
        src = BASE / (name + ".dmg")
        require(
            src.stat().st_size == blocks * 4096 and not src.stat().st_size % CHUNK,
            "unexpected image size",
        )
        start = len(data)
        h = hashlib.sha256()
        with src.open("rb") as f:
            while b := f.read(CHUNK):
                h.update(b)
                data.extend(hashlib.sha256(b).digest())
        require(
            h.hexdigest() == cfg[key + "_image_sha256"], "system image digest mismatch"
        )
        uid = cfg[key + "_volume_uuid"]
        digest = hashlib.sha384(
            b"Gaokun3/26C5035r/128K" + uuid.UUID(uid).bytes + h.digest() + data[start:]
        ).digest()
        fields = lambda buf: "{" + ",".join(map(str, buf)) + "}"
        header.append(
            f'{{{index},{lba},{n},{blocks * 8},{start},"{uid}",'
            + fields(uuid.UUID(part).bytes_le)
            + ","
            + fields(digest)
            + "},"
        )
        report.append(
            {
                "slot": index,
                "lba": lba,
                "sectors": n,
                "apfs_blocks": blocks,
                "partition": part,
                "volume": uid,
                "sha256": h.hexdigest(),
            }
        )
    # DarwinBoot's three-record RootPolicies envelope. The compiled digest
    # pins the entire envelope and every lookup follows the compiled offsets.
    prefix = 32 + len(PARTS) * 16
    envelope = bytearray(
        struct.pack("<8sQQQ", b"VROOTB01", 1, len(PARTS), len(data) + prefix)
    )
    pos = prefix
    for row in report:
        size = row["apfs_blocks"] * 4096 // CHUNK * 32
        envelope.extend(struct.pack("<QQ", pos, size))
        pos += size
    envelope.extend(data)
    require(pos == len(envelope), "inconsistent hash index")
    stamp = hashlib.sha256(envelope).digest()
    header.extend(
        [
            "};",
            f"constexpr unsigned hashBytes={len(data)}, prefix={prefix};",
            "constexpr uint8_t policyDigest[]={" + ",".join(map(str, stamp)) + "};",
            "}",
        ]
    )
    for name, blob in [
        ("GaokunImages.h", ("\n".join(header) + "\n").encode()),
        ("System.vroot", envelope),
        ("roots.json", (json.dumps(report, indent=2) + "\n").encode()),
    ]:
        p = DIR / name
        t = p.with_suffix(".new")
        t.write_bytes(blob)
        t.replace(p)
    print("Verified", len(data) // 32, "chunks in three source images")


if __name__ == "__main__":
    build()
