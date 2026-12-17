"""Compare the recovered reference and the isolated experiments. Symbol names alone do not establish parity."""

import json
import os
import plistlib
import re
import struct
import tomllib
import zlib

from d30 import HASH, KERNEL, MENU, digest, require
from stack import R, read
from storage import LLVM, D
from va_check import inspect

GROUPS = {
    "cpu_memory": r"(3_|_cpufreq|_dczva|_isa)",
    "services": r"_(clock|power|rtc|lockdown|directory)",
    "metal_display": r"_(a690|cpu_metal|panel|orientation|backlight|bl_)",
    "input_connectivity": r"_(usb|i2c|cover|smartcover|buttons|smmu|ec_)",
    "storage": r"_(nvme|ram_root|media_snapshot|dsc_)",
    "diagnostics": r"_(hud|crash|log|panic|xpc|pid1|probe_cache)",
}


def inventory(path):
    text = read(LLVM / "llvm-nm", "--defined-only", path)
    names = {s for s in re.findall(r"^[0-9a-f]+ [A-Za-z] _([A-Za-z_0-9]+)$", text, re.MULTILINE)}
    board = {n for n in names if n.startswith("gaokun")}
    return board, sorted(
        n
        for n in names
        if n.startswith(
            (
                "sysctl__security_mac_lockdown_mode_state_public",
                "cpu_metal_jit",
                "gk_metal_",
                "gk_clock_",
                "gk_ws_",
            )
        )
    )


def files(backup):
    raw = (backup / (KERNEL + ".gpuaddon")).read_bytes()
    magic, count, _, size = struct.unpack_from("<8sIIQ", raw)
    require(magic == b"NGPUADD2" and count == 12 and len(raw) == size, "addon header")
    at = 24
    result = {}
    for _ in range(count):
        n, _, length, packed = struct.unpack_from("<IIQQ", raw, at)
        at += 24
        name = raw[at : at + n - 1].decode()
        at += (n + 7) & ~7
        data = zlib.decompress(raw[at : at + packed])
        at += (packed + 7) & ~7
        require(len(data) == length and name not in result, "addon entry")
        result[name] = length
        if name.endswith("Contents/Info.plist") and "GaokunCpuMetal26.bundle" in name:
            info = plistlib.loads(data)
            require(info["CFBundleExecutable"] == "XnuCpuMetal", "wrong plugin executable")
    require(at == size, "addon extent")
    return result


def main():
    backup = max((R / ".local/backups").glob("D30-Screen-*"))
    require(all(digest(backup / p) == h for p, h in HASH.items()), "D30 input changed")
    variants = {
        "D30": backup / KERNEL,
        **{
            k: D / k / "kernel.macho"
            for k in ("public", "metal", "metal-clock", "metal-render", "metal-scale")
        },
    }
    observed = {k: inventory(p) for k, p in variants.items()}
    reference = observed["D30"][0]
    report = {
        "scope": "Offline identity and exact names. Missing names can include renamed or replaced implementations. No hardware qualification.",
        "baseline_files_checked": len(HASH),
        "D30_addon_bytes": files(backup),
        "board_symbols": {},
        "kernels": {},
    }
    for name in sorted(reference):
        group = next((k for k, v in GROUPS.items() if re.match("gaokun" + v, name)), "other")
        report["board_symbols"].setdefault(group, {})[name] = [
            k for k, v in observed.items() if k != "D30" and name in v[0]
        ]
    for k, path in variants.items():
        b, extra = observed[k]
        report["kernels"][k] = {
            **inspect(path),
            "matched_names": len(reference & b),
            "new_names": sorted(b - reference),
            "additional_markers": extra,
        }
    report["d30_board_symbol_count"] = len(reference)
    entry = tomllib.loads((backup / MENU).read_text())["entry"][0]
    report["D30_boot_options"] = entry["args"].split()
    cfg = D.parent / "qemu/metal-7-100-clock-jit-refresh-scale-6g/stage/EFI/UniXNU/unixnu.toml"
    if cfg.exists():
        virtual = tomllib.loads(cfg.read_text())["entry"][0]["args"].split()
        report["D30_only_options"] = sorted(set(report["D30_boot_options"]) - set(virtual))
        report["VM_only_options"] = sorted(set(virtual) - set(report["D30_boot_options"]))
    dest = R / "evidence/d30-audit.json"
    dest.write_text(json.dumps(report, indent=2) + "\n")
    print(
        "D30 symbols",
        len(reference),
        "groups",
        {k: len(v) for k, v in report["board_symbols"].items()},
    )


if __name__ == "__main__":
    os.umask(0o077)
    main()
