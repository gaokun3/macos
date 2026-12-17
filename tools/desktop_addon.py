"""Pin and package only the two owner-built arm64e macOS 27 graphics images."""

import hashlib
import itertools
import json
import os
import plistlib
import struct
import subprocess as sp
import sys
import tempfile
import zlib
from pathlib import Path

from d30 import HASH, KERNEL, R, digest, require

BUILD = R / ".build"
TOOLS = BUILD / "src/UniXNU/scripts"
PLUGIN = BUILD / "build/adreno-metal-plugin-macos27"
NAME = "NativeAdrenoMetal.bundle"
CDHASH = {
    "NativeAdrenoMetal": "aee752a098556b8e2a14813529b68266a0e61523",
    "libvulkan_freedreno.dylib": "e1451ee22a53318b3438613faeb9a5245f39dfed",
}


def modules(blob):
    (n,) = struct.unpack_from("<I", blob)
    offsets = [*struct.unpack_from(f"<{n}I", blob, 4), len(blob)]
    require(
        offsets[0] == 4 * (n + 1) and offsets == sorted(set(offsets)),
        "bad trust offsets",
    )
    return [blob[a:b] for a, b in itertools.pairwise(offsets)]


def validate(addon, trust, base):
    data = addon.read_bytes()
    magic, count, reserved, total = struct.unpack_from("<8sIIQ", data)
    require(
        (magic, count, reserved, total) == (b"NGPUADD2", 6, 0, len(data)), "GPU header"
    )
    names = {
        "Info.plist",
        "_CodeSignature/CodeResources",
        "Resources/gpu-build.json",
        *("MacOS/" + name for name in CDHASH),
    }
    published = False
    at = 24
    for _ in range(count):
        n, mode, size, packed = struct.unpack_from("<IIQQ", data, at)
        at += 24
        prefix = f"GPUBundles/{NAME}/Contents/"
        key = data[at : at + n - 1].decode()
        file = key.removeprefix(prefix)
        require(data[at + n - 1] == 0, "unterminated addon name")
        at += (n + 7) & ~7
        payload = zlib.decompress(data[at : at + packed])
        if key == "GPUBundles/NativeAdrenoMetal.publish":
            require(
                not published and (payload, size, mode) == (b"1\n", 2, 0o644),
                "publication marker",
            )
            published = True
        else:
            require(key.startswith(prefix) and file in names, "unexpected addon file")
            names.remove(file)
            require(
                len(payload) == size
                and payload == (PLUGIN / NAME / "Contents" / file).read_bytes()
                and mode == (0o755 if file.startswith("MacOS/") else 0o644),
                "addon roundtrip",
            )
        at += (packed + 7) & ~7
    require(at == total and published and not names, "addon extent")
    old, new = modules(base.read_bytes()), modules(trust.read_bytes())
    require(
        digest(base) == HASH[KERNEL + ".trustcache"] and old == new[:-1],
        "base trust changed",
    )
    v, _, count = struct.unpack_from("<I16sI", new[-1])
    require(
        (v, count) == (2, 2)
        and new[-1][24:]
        == b"".join(
            bytes.fromhex(h) + bytes([2, 0, 0, 0]) for h in sorted(CDHASH.values())
        ),
        "unexpected additional trust entries",
    )


def stage(out):
    bundle = PLUGIN / NAME
    trust = json.loads((PLUGIN / "trust.json").read_text())
    contents = bundle / "Contents"
    require(
        plistlib.loads((contents / "Info.plist").read_bytes())["NSPrincipalClass"]
        == "NativeAdrenoMetalDevice"
        and json.loads((contents / "Resources/gpu-build.json").read_text())["target"]
        == "macos27",
        "target",
    )
    for name, want in CDHASH.items():
        image = contents / "MacOS" / name
        sp.run(["codesign", "--verify", "--strict", image], check=True)
        facts = sp.check_output(
            ["codesign", "-dvvv", image], stderr=sp.STDOUT, text=True
        )
        require(
            "thin (arm64e)" in facts
            and "CDHash=" + want in facts.splitlines()
            and trust["turnip_cdhash" if name.endswith("dylib") else "cdhash"] == want,
            "unrecognized GPU image",
        )
    base = max((R / ".local/backups").glob("D30-Screen-*")) / (KERNEL + ".trustcache")
    out.mkdir(exist_ok=True, parents=True)
    with tempfile.TemporaryDirectory(dir=out) as t:
        work = Path(t)
        (work / NAME).symlink_to(bundle)
        addon, cache = work / "Desktop.gpuaddon", work / "Desktop.trustcache"
        sp.run(
            [
                sys.executable,
                TOOLS / "make-gpu-addon.py",
                "--publish",
                "--no-daemon",
                "--allow-no-shader-cache",
                "--prefix",
                "GPUBundles",
                addon,
            ],
            check=True,
            env=dict(os.environ, ADRENO_PLUGIN_DIR=t),
        )
        sp.run(
            [
                sys.executable,
                TOOLS / "trust-append-module.py",
                base,
                cache,
                *CDHASH.values(),
            ],
            check=True,
        )
        validate(addon, cache, base)
        header = work / "DesktopPayload.h"
        header.write_text(
            f"constexpr uint64_t addonLength={addon.stat().st_size};\n"
            + "constexpr uint8_t addonDigest[]={"
            + ",".join(map(str, hashlib.sha256(addon.read_bytes()).digest()))
            + "};\n"
        )
        for file in (addon, cache, header):
            file.replace(out / file.name)


if __name__ == "__main__":
    stage(BUILD / "native")
