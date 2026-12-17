"""Reconstruct a signed UniXNU volume policy from a pinned header and the original System image."""

import hashlib
import os
import struct
import subprocess as sp
import sys
import tempfile
import uuid
from pathlib import Path

import storage_disk as disk
from d30 import require
from stack import U, X

SHENG = X / "src/UniXNU-sheng"
VR = U / "kits/VerifiedRoot"
D = disk.D / "verified"
POLICY = SHENG / "scripts/policies/macos-27.3-26C5035r/OS"
BUNDLE = D / "System.vroot"


def inputs(cache=False):
    import json

    from stack import R

    pin = json.loads((R / "sources.json").read_text())["UniXNU/UniXNU-sheng"]

    def pinned(name):
        return sp.check_output(
            [
                "git",
                "-C",
                SHENG,
                "show",
                pin
                + ":"
                + str((POLICY.parent / ("SystemOS" if cache else "OS") / name).relative_to(SHENG)),
            ]
        )

    header = pinned("manifest.header.bin")
    key = pinned("trusted-key.bin")
    uid = uuid.UUID(
        disk.PROFILE["root"]["systemos_volume_uuid" if cache else "os_volume_uuid"]
    ).bytes
    require(
        len(header) == 544
        and header[:8] == b"VROOT01\0"
        and header[40:56] == uid
        and header[56:88].hex()
        == (disk.PROFILE["root"]["systemos_image_sha256"] if cache else disk.OS_HASH),
        "wrong policy",
    )
    require(len(key) == 395 and hashlib.sha256(key).digest() == header[120:152], "key identity")
    return header, key


def prepare():
    D.mkdir(parents=True, exist_ok=True)
    header, _key = inputs()
    source = disk.system()
    size, count = struct.unpack_from("<QQ", header, 24)
    require(size == source.size == 4096 * count, "volume length")
    total = 48 + len(header) + 32 * count
    require(total < 128 * 1024**2, "DarwinBoot policy handoff limit")
    with tempfile.TemporaryDirectory(dir=D) as temp:
        dest = Path(temp) / "policy"
        h = hashlib.sha256()
        full = hashlib.sha256()
        with dest.open("wb") as out:
            out.write(struct.pack("<8s5Q", b"VROOTB01", 1, 1, total, 48, total - 48))
            out.write(header)
            for block in source.blocks():
                require(len(block) % 4096 == 0, "block alignment")
                full.update(block)
                buf = memoryview(block)
                table = b"".join(
                    hashlib.sha256(buf[i : i + 4096]).digest() for i in range(0, len(block), 4096)
                )
                h.update(table)
                out.write(table)
        require(
            full.hexdigest() == disk.OS_HASH
            and dest.stat().st_size == total
            and h.digest() == header[88:120],
            "untrusted hash table",
        )
        dest.replace(BUNDLE)
    print("Matched original signed header", count, "blocks", h.hexdigest())


if __name__ == "__main__":
    os.umask(0o077)
    if sys.argv[1:] == ["cache"]:
        h, k = inputs(True)
        head, key = inputs()
        require(key == k and BUNDLE.is_file(), "prepare verified root first")
        first = BUNDLE.read_bytes()[48:]
        require(
            first[:544] == head and hashlib.sha256(first[544:]).digest() == head[88:120],
            "bad root policy",
        )
        src = disk.system(True)
        count = struct.unpack_from("<Q", h, 32)[0]
        total = 64 + len(first) + 544 + count * 32
        require(src.size == count * 4096 and total < 130 * 1024**2, "cache handoff")
        folder = disk.D / "cache"
        folder.mkdir(parents=True, exist_ok=True)
        with tempfile.TemporaryDirectory(dir=folder) as tmp:
            file = Path(tmp) / "both"
            with file.open("wb") as out:
                out.write(
                    struct.pack(
                        "<8s7Q",
                        b"VROOTB01",
                        1,
                        2,
                        total,
                        64,
                        len(first),
                        64 + len(first),
                        544 + count * 32,
                    )
                )
                out.write(first)
                out.write(h)
                hashes = hashlib.sha256()
                image = hashlib.sha256()
                for block in src.blocks():
                    image.update(block)
                    buf = memoryview(block)
                    table = b"".join(
                        hashlib.sha256(buf[i : i + 4096]).digest()
                        for i in range(0, len(block), 4096)
                    )
                    out.write(table)
                    hashes.update(table)
            require(
                hashes.digest() == h[88:120]
                and image.digest() == h[56:88]
                and file.stat().st_size == total,
                "SystemOS authentication",
            )
            file.replace(folder / "System.vroot")
        print("SystemOS signed policy matched", count, total)
    else:
        prepare()


def compile_policy(tree, out, kernel_cpp):
    header, key = inputs()
    size = struct.unpack_from("<Q", header, 24)[0]
    cache = os.environ.get("GK3_SYSTEMOS_VM") == "1"
    second = inputs(True)[0] if cache else b""
    extra = struct.unpack_from("<Q", second, 24)[0] if cache else 0
    total = (size + extra) // 512 + 4096
    front, back = disk.layout("system", size, total - 1, extra)
    layout = front.ljust(1 << 20, b"\0") + back.rjust(1 << 20, b"\0")
    digests = b"".join(
        hashlib.sha256(layout[i : i + 4096]).digest() for i in range(0, len(layout), 4096)
    )
    with (out / "SystemPolicy.h").open("w") as f:
        f.write(f"constexpr uint64_t kDiskBlocks={total};\n")
        f.write('constexpr char kSystemUUID[]="' + disk.PROFILE["root"]["os_volume_uuid"] + '";\n')
        f.write(f"constexpr uint64_t kOSBlocks={size // 512};\n")
        f.write(
            'constexpr char kCacheUUID[]="' + disk.PROFILE["root"]["systemos_volume_uuid"] + '";\n'
        )
        for name, b in [
            ("kCacheHeader", second or bytes(544)),
            ("kOriginalHeader", header),
            ("kLayoutHashes", digests),
            ("verified_root_key", key),
        ]:
            qual = 'extern "C" const' if name == "verified_root_key" else "constexpr"
            f.write(qual + " uint8_t " + name + "[]={" + ",".join(map(str, b)) + "};\n")
    flags = [
        "-I" + str(VR / "include"),
        "-I" + str(U / "drivers/VirtioMmioBlock"),
        "-DNATIVE_VERIFIED_POLICY_HANDOFF=1",
        "-DGK3_VERIFIED_VM=1",
        f"-DGK3_SYSTEMOS_VM={int(cache)}",
    ]
    src = SHENG / "package/SourceRootBinding.cpp"
    binding = out / "NvmeRootBinding.cpp"
    binding.write_text(
        src.read_text().replace("native_ufs_block_authenticates", "gk_block_authenticates")
    )
    loader = SHENG / "package/SourceRootPolicies.cpp"
    if cache:
        patched = out / "SourceRootPoliciesDual.cpp"
        original = loader.read_text()
        require(original.count("length > 128ULL * 1024 * 1024") == 1, "policy size guard")
        patched.write_text(
            original.replace("length > 128ULL * 1024 * 1024", "length > 130ULL * 1024 * 1024")
        )
        loader = patched
    objects = []
    for file in [
        VR / "src/verified_root.c",
        VR / "adapters/xnu_crypto.c",
        loader,
        binding,
    ]:
        obj = out / (file.stem + ".o")
        kernel_cpp(tree, file, obj, flags + ["-mgeneral-regs-only"])
        objects.append(obj)
    return flags, objects
