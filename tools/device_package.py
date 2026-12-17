"""Build the native single-entry test package, verifying the historical D30 reference."""

import hashlib
import json
import os
import re
import shutil
import struct
import sys
import tempfile
import tomllib
from pathlib import Path

import desktop_addon
from d30 import HASH, KERNEL, MENU, B, R, digest, require
from device import LLVM, OUT
from rebuild import OS, C, U, Z, props
from stack import read

D31 = KERNEL.replace("kernel-test", "kernel-d31")
EXTRA = ("", ".adt", ".trustcache", ".vroot")
BACKUP = "EFI/UniXNU/unixnu.pre-D31.bak"
TARGETS = [D31 + s for s in EXTRA] + [MENU]
ENTRY = "macos-27-d31"


def menu(release="D34.2", *, single=False):
    require(
        release
        in {
            "D31",
            "D31.1",
            "D32",
            "D32.1",
            "D33",
            "D33.1",
            "D33.2",
            "D33.3",
            "D33.4",
            "D34",
            "D34.1",
            "D34.2",
        },
        "unknown release",
    )
    text = (B / "D30-Screen.toml").read_bytes()
    require(hashlib.sha256(text).hexdigest() == HASH[MENU], "invalid D30 menu")
    old = tomllib.loads(text.decode())
    skip = {
        "gpu-addon",
        "gaokun-power",
        "gaokun-rtc",
        "offline-hid-input",
        "gaokun-buttons",
        "ml-timeout-interrupt-masked-b",
        "gaokun-hud",
        "gaokun-touch",
        "touch-hid",
        "touch-rot",
        "touch-pointer",
        "gaokun-a690",
        "gaokun-panic-wait",
    }
    args = [
        a for a in old["entry"][0]["args"].split() if a.partition("=")[0] not in skip
    ]
    args.extend(["gaokun-native=1", "gaokun-cpu-metal=1", "gaokun-timer-check=1"])
    if release.startswith(("D32", "D33", "D34")):
        args.append("gaokun-a690-cold=1")
    if release.startswith(("D33", "D34")):
        args[args.index("gaokun3-cpufreq=0")] = "gaokun3-cpufreq=1"
        args.append("gaokun-touch=1")
        if release == "D33.1":
            args[args.index("offline-legacy-unit-scale=2")] = (
                "offline-legacy-unit-scale=1"
            )
    if release.startswith("D34"):
        args = [
            a
            for a in args
            if a.partition("=")[0] not in ("gaokun-cpu-metal", "cpu-metal-jit")
        ]
        args.append("gpu-addon=1")
        if release in ("D34.1", "D34.2"):
            require("vsync-fixed=1" in args, "unrecognized display timing")
            args[args.index("vsync=120")] = "vsync=60"
            args.extend(["fb-half=2", "gaokun-present-fence=1"])
    require(
        len(" ".join(args)) < 1024
        and len({a.partition("=")[0] for a in args}) == len(args),
        "args",
    )
    new = (
        text
        + f'''
[[entry]]
id = "{ENTRY}"
title = "macOS 27.3 - {release} Native / Log"
type = "xnu"
path = "Payloads/kernel-d31.macho"
args = "{" ".join(args)}"
'''.encode()
    )
    cfg = tomllib.loads(new.decode())
    require(
        cfg["boot"]["default"] == old["entry"][0]["id"]
        and len(cfg["entry"]) == 2
        and cfg["entry"].pop()["id"] == ENTRY
        and cfg == old,
        "D30 changed",
    )
    if single or release.startswith(("D32", "D33", "D34")):
        if release.startswith("D33"):
            new = new.replace(b"Native / Log", b"Touch / EPSS / A690")
        if release.startswith("D34"):
            new = new.replace(b"Native / Log", b"A690 Metal / Touch")
        if release.startswith("D32"):
            new = new.replace(b"Native / Log", b"A690 Cold / Log")
        before = new.split(b"[[entry]]", 1)[0].replace(
            b'default = "macos-27-nvme"', f'default = "{ENTRY}"'.encode()
        )
        new = before + b"[[entry]]" + new.rsplit(b"[[entry]]", 1)[1]
        one = tomllib.loads(new.decode())
        require(
            len(one["entry"]) == 1
            and one["entry"][0]["id"] == one["boot"]["default"] == ENTRY,
            "single entry",
        )
    return new


def adt(path, desktop=False):
    sys.path.insert(0, str(U / "scripts"))
    from unixnu.devicetree import generate
    from unixnu.profiles import merge

    old = props(path.read_bytes())
    chosen = "/device-tree/chosen"
    identity = int.from_bytes(old[chosen]["unique-chip-id"], "little")
    dt = generate(
        C / "gaokun3.dtb",
        merge(OS, tomllib.loads((Z / "board.toml").read_text())),
        unique_chip_id=hex(identity),
        trust=True,
        addon=desktop,
        root_policies=True,
    )
    new = props(dt)
    node = old[chosen + "/memory-map"]
    require(node.get("GpuAddon") == bytes(16), "invalid D30 GPU payload slot")
    if not desktop:
        del node["GpuAddon"]
    node["RootPolicies"] = bytes(16)
    require(len(new[chosen]["random-seed"]) == 256, "seed size")
    old[chosen]["random-seed"] = new[chosen]["random-seed"]
    require(new == old, "board drift")
    return dt


def abi(folder):
    report = json.loads((folder / "device.json").read_text())
    binary = folder / "kernel.macho"
    require(
        report["sha256"] == folder.name == digest(binary)
        and report["missing"] == report["prelink_stubs"] == 0
        and report["build"] == "26C5035r"
        and report["page_bytes"] == 16384,
        "candidate mismatch",
    )
    nm = read(LLVM / "llvm-nm", "--defined-only", binary)
    exports = {}
    for addr, kind, name in re.findall(
        r"^([a-f0-9]+) ([AST]) (\S+)$", nm, re.MULTILINE
    ):
        if (
            "IOBlockStorageDevice" in name
            or "IOAccelerator" in name
            or "IOHIDDevice" in name
        ):
            exports.setdefault((name, kind), set()).add(int(addr, 16))
    defs = re.findall(
        r"^\.set (\S+), 0x([0-9a-f]+)$",
        (folder / "StorageAddresses.S").read_text(),
        re.MULTILINE,
    )
    touch = "_gaokun_touch_start" in nm
    require(len(defs) == (118 if touch else 46), "native ABI list")
    if touch:
        for symbol in (
            "_gaokun_frame_timing",
            "_gaokun_perf_start",
            "__ZTV11GaokunTouch",
        ):
            require(symbol in nm, "missing " + symbol)
    for name, address in defs:
        orig = name.removesuffix(".original")
        original = exports.get((orig, "T" if name != orig else "S"), set())
        require(
            original == {int(address, 16)} == exports.get((name, "A")),
            "wrong final ABI " + name,
        )
    for symbol in (
        "_gaokun_preempt_sample",
        "_gaokun_log_tick",
        "_gaokun_log_panic",
        "_gaokun_session_start",
        "_gaokun_nvme_probe",
        "_native_legacy_swap_accepted_count",
        "_gk_scaled_frames",
        "startColdProvider",
        "gpuPasCall",
    ):
        require(symbol in nm, "no " + symbol)
    contents = binary.read_bytes()
    if any(
        marker in contents
        for marker in (
            b"Gaokun3 D32 macOS 27.3 26C5035r",
            b"Gaokun3 D32.1 macOS 27.3 26C5035r",
            b"Gaokun3 D33 macOS 27.3 26C5035r",
            b"Gaokun3 D33.1 macOS 27.3 26C5035r",
            b"Gaokun3 D33.2 macOS 27.3 26C5035r",
            b"Gaokun3 D33.3 macOS 27.3 26C5035r",
            b"Gaokun3 D33.4 macOS 27.3 26C5035r",
            b"Gaokun3 D34 macOS 27.3 26C5035r",
            b"Gaokun3 D34.1 macOS 27.3 26C5035r",
            b"Gaokun3 D34.2 macOS 27.3 26C5035r",
        )
    ):
        for symbol in (
            "_gaokun_mount_summary",
            "_gaokun_wait_boot_media",
            "_gaokun_gpu_launch",
            "armcpu_gaokun_gpu_reserve",
            "_gaokun_gpu_log",
            "startHardware",
            "voteRsc",
            "ArmSmmu4KAttachStreams",
            "A690GmuColdStart",
            "startCp",
        ):
            require(symbol in nm, "missing cold start dependency " + symbol)
        require(
            b"gaokun-a690-cold" in contents
            and b"submitted=%u completed=%u init=" in contents,
            "no physical reporting",
        )
        if (
            b"Gaokun3 D33 macOS" in contents
            or b"Gaokun3 D33.1 macOS" in contents
            or b"Gaokun3 D33.2 macOS" in contents
            or b"Gaokun3 D33.3 macOS" in contents
            or b"Gaokun3 D33.4 macOS" in contents
            or b"Gaokun3 D34 macOS" in contents
            or b"Gaokun3 D34.1 macOS" in contents
            or b"Gaokun3 D34.2 macOS" in contents
        ):
            require(
                touch
                and b"gaokun3-cpufreq" in contents
                and b"gaokun-touch" in contents,
                "missing input or EPSS",
            )
            release = (
                "D34.2"
                if b"Gaokun3 D34.2 macOS" in contents
                else "D34.1"
                if b"Gaokun3 D34.1 macOS" in contents
                else "D34"
                if b"Gaokun3 D34 macOS" in contents
                else "D33.4"
                if b"Gaokun3 D33.4 macOS" in contents
                else "D33.3"
                if b"Gaokun3 D33.3 macOS" in contents
                else "D33.2"
                if b"Gaokun3 D33.2 macOS" in contents
                else "D33.1"
                if b"Gaokun3 D33.1 macOS" in contents
                else "D33"
            )
        else:
            release = "D32.1" if b"Gaokun3 D32.1 macOS" in contents else "D32"
    elif b"Gaokun3 D31.1 macOS 27.3 26C5035r" in contents:
        for symbol in ("_gaokun_mount_summary", "_gaokun_wait_boot_media"):
            require(symbol in nm, "missing boot volume dependency " + symbol)
        release = "D31.1"
    else:
        require(
            b"Gaokun3 D31 macOS 27.3 26C5035r" in contents,
            "unrecognized journal version",
        )
        release = "D31"
    if release == "D34.2":
        require(
            b"ASID readback CB0=%u CB1=%u" in contents
            and b"ASID mismatch lease=" in contents,
            "missing board ASID checks",
        )
    if release in ("D34.1", "D34.2"):
        for symbol in (
            "_gaokun_await_flush",
            "_gaokun_flush_epoch",
            "_gk_present",
            "_gaokun_desktop_live",
        ):
            require(symbol in nm, "missing D34.1 dependency " + symbol)
        require(
            b"gaokun-present-fence" in contents and b"fb-half" in contents,
            "display flags absent",
        )
    if release.startswith("D34"):
        for symbol in (
            "_native_adreno_accelerator_allocate",
            "_native_adreno_publish",
            "_gaokun_gpu_sample",
            "NativeAdrenoVm9installCp",
            "AGXDeviceUserClient",
        ):
            require(symbol in nm, "missing hardware desktop interface " + symbol)
        require(
            "_gaokun_cpu_metal_probe" not in nm
            and b"NativeAdrenoMetalDevice" in contents
            and b"cpu-metal-jit" not in contents
            # The base UniXNU XNU has the NativeSandboxGrantProcess property
            # reader. The physical driver neither sets it nor issues a grant.
            and b"NativeSandboxGrant\x00" not in contents,
            "wrong GPU provider or policy",
        )
    else:
        require("_gaokun_cpu_metal_probe" in nm, "missing original software provider")
    root = (folder / "System.vroot").read_bytes()
    require(
        struct.unpack_from("<8sQQQ", root) == (b"VROOTB01", 1, 3, len(root))
        and hashlib.sha256(root).digest() in contents,
        "unbound root policy",
    )
    print(
        "Verified",
        len(defs),
        "linked native imports, root policy and physical symbols",
    )
    return release


def package(*, installed=False, reference=None):
    os.umask(0o077)
    name = (
        reference
        or (OUT / ("installed" if installed else "candidate")).read_text().strip()
    )
    require(re.fullmatch("[a-f0-9]{64}", name), "invalid build ID")
    folder = OUT / name
    release = abi(folder)
    original = max((R / ".local/backups").glob("D30-Screen-*"))
    for path, h in HASH.items():
        require(digest(original / path) == h, "invalid backup " + path)
    desktop = release.startswith("D34")
    targets = TARGETS + ([D31 + ".gpuaddon"] if desktop else [])
    base = original / (KERNEL + ".trustcache")
    trust = folder / "Desktop.trustcache" if desktop else base
    if desktop:
        addon = folder / "Desktop.gpuaddon"
        desktop_addon.validate(addon, trust, base)
        require(
            bytes.fromhex(digest(addon)) in (folder / "kernel.macho").read_bytes(),
            "unbound GPU addon",
        )
    dest = OUT / "packages" / name
    dest.parent.mkdir(exist_ok=True)
    if not dest.exists():
        require(not installed, "installed package is missing")
        with tempfile.TemporaryDirectory(dir=dest.parent) as tmp:
            tree = Path(tmp) / "entry"
            (tree / D31).parent.mkdir(parents=True)
            shutil.copyfile(folder / "kernel.macho", tree / D31)
            shutil.copyfile(folder / "System.vroot", tree / (D31 + ".vroot"))
            shutil.copyfile(trust, tree / (D31 + ".trustcache"))
            if desktop:
                shutil.copyfile(addon, tree / (D31 + ".gpuaddon"))
            (tree / (D31 + ".adt")).write_bytes(
                adt(original / (KERNEL + ".adt"), desktop)
            )
            (tree / MENU).write_bytes(menu(release))
            hashes = {path: digest(tree / path) for path in targets}
            (tree / "sha256.json").write_text(json.dumps(hashes, indent=2) + "\n")
            tree.rename(dest)
    manifest = json.loads((dest / "sha256.json").read_text())
    require(
        manifest == {p: digest(dest / p) for p in targets}
        and manifest[D31] == name
        and manifest[D31 + ".trustcache"] == digest(trust)
        and (not desktop or manifest[D31 + ".gpuaddon"] == digest(addon))
        and manifest[D31 + ".vroot"] == digest(folder / "System.vroot")
        and (dest / MENU).read_bytes() == menu(release),
        "package drift",
    )
    expected = props(adt(original / (KERNEL + ".adt"), desktop))
    got = props((dest / (D31 + ".adt")).read_bytes())
    for d in (expected, got):
        require(len(d["/device-tree/chosen"].pop("random-seed")) == 256, "random seed")
    require(expected == got, "changed ADT")
    print("Validated", release, "package", dest)
    return dest, manifest


if __name__ == "__main__":
    package()
