"""Read a finished, unmounted 26C62 image. Bind the immutable volumes' allocated runs.

Reuse the OnePlus offline APFS reader. The two sealed Apple cryptexes have
additional physical file extent trees and no-header virtual nodes. Never edit
these trees or hash free space, Data blocks, or mutable container checkpoints.
"""

import hashlib
import importlib.util
import json
import mmap
import struct
import sys
import uuid

import release_apfs as rel
from d30 import digest, require
from stack import R, U, read

from paths import upstream_repo
REF = upstream_repo("onepluspad-2pro-macos")
PIN = "190aa67ffd3069f0e4b33e0123f2e9b8c246e615"
PAGE = 4096
# GPT unique partition GUID for the original author's p6. Third-party layouts provide
# "store_guid" (PARTUUID of their p6); GkImages::storeGuid is matched against that GPT entry.
LEGACY_STORE_GUID = "bc7f75c9-4409-4704-829e-a929708bf65c"


def store_guid(layout):
    value = layout.get("store_guid")
    if value is None:
        legacy = (layout["os"].upper() == rel.LEGACY_SYSTEM.decode().upper()
                  and layout["bytes"] == rel.LEGACY_BYTES)
        require(legacy, "APFS layout must include store_guid (p6 GPT PARTUUID) for a non-author container")
        value = LEGACY_STORE_GUID
    try:
        return str(uuid.UUID(value)).upper()
    except ValueError as exc:
        raise ValueError("APFS layout store_guid is not a UUID") from exc


def reader():
    path = REF / "image/apfs-tools/scripts"
    for name in ("apfs-add-volumes.py", "grow-data-store.py", "data_store.py"):
        target = path / name
        require(
            read("git", "-C", REF, "hash-object", target)
            == read(
                "git", "-C", REF, "rev-parse", PIN + ":" + str(target.relative_to(REF))
            ),
            "unreviewed APFS tool " + name,
        )
    sys.path[:0] = [str(REF / "image"), str(U / "drivers/DarwinBoot/Test")]
    spec = importlib.util.spec_from_file_location(
        "apfstools", path / "apfs-add-volumes.py"
    )
    lib = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(lib)
    return lib


def runs(lib, bs, block, sb, sealed):
    u = lib.u64
    require(
        not u(sb, lib.APSB_SNAPSHOTS)
        and u(sb, lib.APSB_FS_FLAGS) & lib.APFS_FS_UNENCRYPTED,
        "unexpected snapshot or encryption",
    )
    for offset, field in lib.APSB_UNSUPPORTED.items():
        require(bool(u(sb, offset)) == (sealed and offset in (1024, 1032)), field)
    om = u(sb, lib.APSB_OMAP)
    omap = lib.object_block(bs.read([om])[om], om, lib.OBJECT_TYPE_OMAP)
    require(not u(omap, 56), "omap snapshot")
    nodes = lib.read_tree(bs, u(omap, 48))
    meta = [block, om]
    for n in nodes:
        if n.level:
            continue
        for _, _, val, _ in n.records:
            flags, size, addr = struct.unpack_from("<IIQ", n.data, val)
            require(
                size == PAGE and (flags == 0 or sealed and flags == 8),
                "unsupported APFS object",
            )
            meta.append(addr)
    ext = lib.read_tree(bs, u(sb, lib.APSB_EXTENTREF))
    nodes += ext + lib.read_tree(bs, u(sb, lib.APSB_SNAP_META))
    if sealed:
        nodes += lib.read_tree(bs, u(sb, 1032))
    spans = [(x, 1) for x in meta + [n.block for n in nodes]]
    for n in ext:
        if n.level:
            continue
        for key, _, val, _ in n.records:
            k = u(n.data, key)
            require(k >> lib.TYPE_SHIFT == lib.APFS_TYPE_EXTENT, "not extent")
            spans.append((k & lib.OBJ_ID_MASK, u(n.data, val) & lib.OBJ_ID_MASK))
    require(
        sum(length for _, length in spans) == u(sb, lib.APSB_ALLOC) + 1,
        "incomplete volume",
    )
    merged = []
    for pos, length in sorted(spans):
        require(
            pos > 0 and length and pos + length <= rel.SECTORS // 8,
            "extent outside store",
        )
        if merged and pos == sum(merged[-1]):
            merged[-1][1] += length
        else:
            require(not merged or pos > sum(merged[-1]), "aliased volume blocks")
            merged.append([pos, length])
    return merged


def inventory(image, lib, layout):
    bs = lib.Blocks(image)
    txn = lib.Transaction(bs)
    require(
        lib.u64(txn.sb, 40) * PAGE == layout["bytes"] == rel.SECTORS * 512
        and txn.sb[72:88] == uuid.UUID(layout["container"]).bytes,
        "wrong physical store",
    )
    volumes = txn.volumes()
    require(len(volumes) == 4, "expected System/Data/App/SystemOS")
    areas = {}
    for (idx, _, block, sb), name in zip(
        volumes, ("os", "data", "app", "systemos"), strict=True
    ):
        require(sb[240:256] == uuid.UUID(layout[name]).bytes, "wrong volume " + name)
        require(not lib.u64(sb, 72) and not lib.u64(sb, 80), "reserve or quota")
        if idx < 2:
            role = struct.unpack_from("<H", sb, lib.APSB_ROLE)[0]
            require(
                role == lib.ROLES[("S", "D")[idx]]
                and sb[1008:1024] == uuid.UUID(rel.DATA).bytes,
                "volume group mismatch",
            )
        areas[name] = runs(lib, bs, block, sb, idx >= 2)
    spans = sorted(pair for part in areas.values() for pair in part)
    require(
        all(p + n <= t for (p, n), (t, _) in zip(spans, spans[1:])),
        "cross-volume alias",
    )
    return areas


def fields(raw):
    return "{" + ",".join(map(str, raw)) + "}"


def build(out, cfg):
    lib = reader()
    layout = rel.LAYOUT
    guid = store_guid(layout)
    image_path = rel.ROOT / "Shared.raw"
    require(
        image_path.stat().st_size == layout["bytes"] and not image_path.is_symlink(),
        "store size",
    )
    header = [
        "#pragma once",
        "namespace GkImages {",
        "struct Image {unsigned index,position,records; const char *uuid; uint8_t digest[48];};",
        "constexpr uint8_t storeId[]="
        + fields(uuid.UUID(layout["container"]).bytes)
        + ";",
        "constexpr uint8_t storeGuid[]=" + fields(uuid.UUID(guid).bytes_le) + ";",
        "constexpr Image volumes[]={",
    ]
    payload = bytearray()
    report = []
    with (
        image_path.open("rb") as raw,
        mmap.mmap(raw.fileno(), 0, access=mmap.ACCESS_READ) as blob,
    ):
        image = lib.Image.__new__(lib.Image)
        image.map = blob
        areas = inventory(image, lib, layout)
        for slot, (name, source) in enumerate(
            zip(("os", "systemos", "app"), rel.TRUST, strict=True), 6
        ):
            sha = digest(rel.IPSW / source.removesuffix(".aea"))
            uid = layout[name]
            require(
                cfg[name + "_image_sha256"] == sha
                and cfg[name + "_volume_uuid"] == uid,
                "Apple input mismatch " + name,
            )
            start = len(payload)
            for page, count in areas[name]:
                end = page + count
                while page < end:
                    stop = min(page + 32, end)
                    payload.extend(struct.pack("<II", page, stop - page))
                    payload.extend(
                        hashlib.sha256(blob[page * PAGE : stop * PAGE]).digest()
                    )
                    page = stop
            rows = (len(payload) - start) // 40
            stamp = hashlib.sha384(
                b"Gaokun3/26C62/APFS"
                + uuid.UUID(uid).bytes
                + bytes.fromhex(sha)
                + payload[start:]
            ).digest()
            header.append(f'{{{slot},{start},{rows},"{uid}",{fields(stamp)}}},')
            report.append(
                dict(
                    role=name,
                    slot=slot,
                    volume=uid,
                    records=rows,
                    sha256=sha,
                    apfs_blocks=sum(n for _, n in areas[name]),
                )
            )
    prefix = 80
    envelope = bytearray(
        struct.pack("<8sQQQ", b"VROOTB01", 1, 3, prefix + len(payload))
    )
    pos = prefix
    for item in report:
        size = item["records"] * 40
        envelope.extend(struct.pack("<QQ", pos, size))
        pos += size
    envelope.extend(payload)
    require(pos == len(envelope) and pos < 128 << 20, "invalid policy")
    header += [
        "};",
        f"constexpr unsigned hashBytes={len(payload)}, prefix={prefix};",
        "constexpr uint8_t policyDigest[]="
        + fields(hashlib.sha256(envelope).digest())
        + ";",
        "}",
    ]
    out.mkdir(exist_ok=True)
    for name, data in [
        ("GaokunImages.h", ("\n".join(header) + "\n").encode()),
        ("System.vroot", envelope),
        ("roots.json", json.dumps(report, indent=2).encode()),
    ]:
        tmp = out / (name + ".new")
        tmp.write_bytes(data)
        tmp.replace(out / name)
    print(
        "Shared APFS",
        layout["bytes"],
        "immutable blocks",
        [i["apfs_blocks"] for i in report],
    )
