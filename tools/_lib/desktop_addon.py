"""Pin the signed GPU bundle and, on shared APFS, the boot-phase helper."""

import release_apfs as release_os
import hashlib
import itertools
import json
import os
import plistlib
import shutil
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
NM_A690_PLUGIN = BUILD / "nm_a690_plugin"
NM_RELEASES = BUILD / "nm_a690_releases"
NAME = "NativeAdrenoMetal.bundle"
GPU_ONLY = "fdebef805f7604c3ec27ea68f6daff30f38017a825f4491dfbce1996f6c026d1"
BOOT_NAME = "bootshim/apfs_boot_util"
LEGACY_BOOT_SHA = "016d407a0c8004ca86e792f691a675d7e7810873043cfc3aec4c83ddabaee69a"
LEGACY_BOOT_CD = "75b4795804d9cf1ac2498e992dcb4f9acd4fa457"
BOOT_SHA = "2a5d3d576d873eaa6d615f846718f5fa3d836f1a2c98808d8af48aa89a2b39ae"
BOOT_CD = "51fefb0e79acd81782e8cbf35d8d084a2f711404"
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


def _extract_boot_cd(exe):
    sp.run(["codesign", "--verify", "--strict", exe], check=True)
    facts = sp.check_output(["codesign", "-dvvv", exe], stderr=sp.STDOUT, text=True)
    require("thin (arm64e)" in facts and "Identifier=org.gaokun3.apfs_boot_util" in facts.splitlines(),
            "unrecognized APFS boot helper")
    cd = next((line.split("=", 1)[1] for line in facts.splitlines() if line.startswith("CDHash=")), "")
    require(len(cd) == 40, "missing APFS boot helper CDHash")
    return cd


def append_boot_shim(work, addon):
    # UniXNU build-boot-runtime.py::build_boot_shims, with a shared-volume
    # check instead of the System-only assumption. Stable relative object path
    # keeps the linker UUID identical across temporary build directories.
    exe = work / BOOT_NAME
    exe.parent.mkdir()
    sdk = sp.check_output(["xcrun", "--sdk", "macosx", "--show-sdk-path"], text=True).strip()
    cc = ["xcrun", "--sdk", "macosx", "clang", "-target", "arm64e-apple-macos27.0", "-isysroot", sdk]
    src = R / "board/gaokun3/storage/apfs_boot_util.c"
    sp.run([*cc, "-O2", "-Wall", "-Werror", "-c", src, "-o", "boot.o"], cwd=exe.parent, check=True)
    sp.run([*cc, "boot.o", "-framework", "CoreFoundation", "-o", exe.name], cwd=exe.parent, check=True)
    sp.run(["codesign", "--force", "--sign", "-", "--pagesize", "4096",
            "--identifier", "org.gaokun3.apfs_boot_util", exe], check=True)
    boot_cd = _extract_boot_cd(exe)
    boot_sha = digest(exe)
    (exe.parent / "boot.o").unlink()
    combined = work / "combined.bin"
    sp.run([sys.executable, TOOLS / "addon-add-dir.py", addon, combined,
            "bootshim", exe.parent], check=True)
    combined.replace(addon)
    return boot_sha, boot_cd


def _nm_a690_receipt(plugin):
    receipt_path = plugin / "bundle-receipt.json"
    if not receipt_path.is_file():
        return None
    r = json.loads(receipt_path.read_text())
    require(
        r.get("target") == "macos27"
        and r.get("backend") == "native_adreno690"
        and r.get("chip_id") == "0x06090000"
        and r.get("pm4") == "pm4-a690-sysmem"
        and r.get("m2v_runtime") is False
        and r.get("turnip_runtime") is False
        and r.get("signed_executable_sha256") == digest(plugin / NAME / "Contents/MacOS/NativeAdrenoMetal")
        and len(r.get("cdhash", "")) == 40,
        "invalid NativeMetal A690 bundle receipt",
    )
    return r


def _keep_nm_release(addon, plugin):
    # Retain the exact signed inputs for independent checks of older slots.
    dest = NM_RELEASES / digest(addon)
    if dest.is_dir():
        return
    NM_RELEASES.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=NM_RELEASES) as tmp:
        stage = Path(tmp) / "release"
        shutil.copytree(plugin / NAME, stage / NAME)
        shutil.copy2(plugin / "bundle-receipt.json", stage)
        stage.rename(dest)


def validate(addon, trust, base, *, require_shim=False):
    data = addon.read_bytes()
    magic, count, reserved, total = struct.unpack_from("<8sIIQ", data)
    # Detect NativeMetal A690 6-entry shared addon (5 GPU files + 1 APFS bootshim, no Turnip dylib)
    # vs signed Turnip 7-entry shared addon (6 GPU files + 1 APFS bootshim) or legacy 6-entry beta addon.
    nm_a690 = base.name == "Release.trustcache" and count == 6 and digest(addon) != GPU_ONLY
    shared = base.name == "Release.trustcache" and (count == 7 or nm_a690)
    expected_count = 6 if (nm_a690 or not shared) else 7
    require((magic, count, reserved, total) == (b"NGPUADD2", expected_count, 0, len(data)),
            "GPU header")
    # Allow exact six-entry artifacts for rollback/verification of older boots.
    require(shared or (not require_shim and digest(addon) == GPU_ONLY), "missing APFS helper or GPU drift")
    if nm_a690:
        active_plugin = NM_RELEASES / digest(addon)
        if not active_plugin.is_dir():
            active_plugin = NM_A690_PLUGIN  # first M4, predating per-addon snapshots
        receipt = _nm_a690_receipt(active_plugin)
        require(receipt is not None, "missing NativeMetal A690 release receipt")
        active_cdhash = {"NativeAdrenoMetal": receipt["cdhash"]}
    else:
        active_plugin = PLUGIN
        active_cdhash = CDHASH
    names = {
        "Info.plist",
        "_CodeSignature/CodeResources",
        "Resources/gpu-build.json",
        *("MacOS/" + name for name in active_cdhash),
    }
    boot_cd = BOOT_CD
    published = False
    at = 24
    for i in range(count):
        n, mode, size, packed = struct.unpack_from("<IIQQ", data, at)
        at += 24
        prefix = f"GPUBundles/{NAME}/Contents/"
        key = data[at : at + n - 1].decode()
        file = key.removeprefix(prefix)
        require(data[at + n - 1] == 0, "unterminated addon name")
        at += (n + 7) & ~7
        payload = zlib.decompress(data[at : at + packed])
        if shared and i == count - 1:
            helper = hashlib.sha256(payload).hexdigest()
            if not require_shim and helper == LEGACY_BOOT_SHA:
                boot_cd = LEGACY_BOOT_CD
            elif helper == BOOT_SHA:
                boot_cd = BOOT_CD
            else:
                with tempfile.NamedTemporaryFile(delete=False) as tf:
                    tf.write(payload)
                    tmp_exe = Path(tf.name)
                try:
                    boot_cd = _extract_boot_cd(tmp_exe)
                finally:
                    tmp_exe.unlink(missing_ok=True)
            require(key == BOOT_NAME and mode == 0o755 and len(payload) == size, "APFS helper mismatch")
        elif key == "GPUBundles/NativeAdrenoMetal.publish":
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
                and payload == (active_plugin / NAME / "Contents" / file).read_bytes()
                and mode == (0o755 if file.startswith("MacOS/") else 0o644),
                "addon roundtrip",
            )
        at += (packed + 7) & ~7
    require(at == total and published and not names, "addon extent")
    old, new = modules(base.read_bytes()), modules(trust.read_bytes())
    require(
        (digest(base) == HASH[KERNEL + ".trustcache"] if base.name != "Release.trustcache"
         else base.read_bytes() == release_os.trustcache()) and old == new[:-1],
        "base trust changed",
    )
    v, _, count = struct.unpack_from("<I16sI", new[-1])
    hashes = list(active_cdhash.values()) + ([boot_cd] if shared else [])
    require(
        (v, count) == (2, len(hashes))
        and new[-1][24:]
        == b"".join(
            bytes.fromhex(h) + bytes([2, 0, 0, 0]) for h in sorted(hashes)
        ),
        "unexpected additional trust entries",
    )


def stage(out):
    use_nm_a690 = os.environ.get("NATIVE_METAL_A690_DESKTOP") == "1"
    if use_nm_a690:
        require(release_os.ACTIVE, "NATIVE_METAL_A690_DESKTOP requires 26C62 release layout")
        plugin_dir = Path(os.environ.get("GK3_NM_BUNDLE_DIR", NM_A690_PLUGIN)).resolve()
        receipt = _nm_a690_receipt(plugin_dir)
        require(receipt is not None, "missing NativeMetal A690 bundle receipt")
        active_cdhash = {"NativeAdrenoMetal": receipt["cdhash"]}
    else:
        plugin_dir = PLUGIN
        active_cdhash = CDHASH
    bundle = plugin_dir / NAME
    trust = None if use_nm_a690 else json.loads((PLUGIN / "trust.json").read_text())
    contents = bundle / "Contents"
    require(
        plistlib.loads((contents / "Info.plist").read_bytes())["NSPrincipalClass"]
        == "NativeAdrenoMetalDevice"
        and json.loads((contents / "Resources/gpu-build.json").read_text())["target"]
        == "macos27",
        "target",
    )
    for name, want in active_cdhash.items():
        image = contents / "MacOS" / name
        sp.run(["codesign", "--verify", "--strict", image], check=True)
        facts = sp.check_output(
            ["codesign", "-dvvv", image], stderr=sp.STDOUT, text=True
        )
        require(
            "thin (arm64e)" in facts
            and "CDHash=" + want in facts.splitlines()
            and (use_nm_a690 or trust["turnip_cdhash" if name.endswith("dylib") else "cdhash"] == want),
            "unrecognized GPU image",
        )
    out.mkdir(exist_ok=True, parents=True)
    if release_os.ACTIVE:
        base = out / "Release.trustcache"
        base.write_bytes(release_os.trustcache())
    else:
        from paths import optional_d30_backup
        d30 = optional_d30_backup()
        require(d30 is not None, "legacy non-26C62 build requires a D30-Screen backup")
        base = d30 / (KERNEL + ".trustcache")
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
        if not use_nm_a690:
            require(digest(addon) == GPU_ONLY, "signed desktop payload drift")
        boot_cd = None
        if release_os.ACTIVE:
            _, boot_cd = append_boot_shim(work, addon)
        sp.run(
            [
                sys.executable,
                TOOLS / "trust-append-module.py",
                base,
                cache,
                *active_cdhash.values(),
                *([boot_cd] if boot_cd else []),
            ],
            check=True,
        )
        if use_nm_a690:
            _keep_nm_release(addon, plugin_dir)
        validate(addon, cache, base, require_shim=release_os.ACTIVE)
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
