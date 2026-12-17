"""Local checks and packaging. Never contacts the tablet or edits an EFI."""

import datetime
import json
import os
import subprocess as sp
import sys

import audit_platform
import d30
from stack import R, S, X, prepare, read, run, toolchain


def execute(key, *cmd):
    result = sp.run(
        cmd,
        check=False,
        cwd=R,
        text=True,
        stdout=sp.PIPE,
        stderr=sp.STDOUT,
        env={**os.environ, "PYTHONDONTWRITEBYTECODE": "1"},
    )
    (X / f"{key}.log").write_text(result.stdout)
    if result.returncode:
        print(result.stdout[-2600:])
        raise SystemExit(f"{key} failed")
    print(key, "OK", flush=True)
    return result.stdout


def mac_bundle():
    folder = X / "build/adreno-metal-plugin-macos27"
    bundle = folder / "NativeAdrenoMetal.bundle"
    trust = json.loads((folder / "trust.json").read_text())
    run("codesign", "--verify", "--strict", bundle)
    binaries = {}
    for name, key in [
        ("NativeAdrenoMetal", "cdhash"),
        ("libvulkan_freedreno.dylib", "turnip_cdhash"),
    ]:
        p = bundle / "Contents/MacOS" / name
        run("codesign", "--verify", "--strict", p)
        detail = sp.check_output(["codesign", "-dv", "--verbose=4", p], stderr=sp.STDOUT, text=True)
        if (
            read("lipo", "-archs", p) != "arm64e"
            or "CDHash=" + trust[key] not in detail
            or "Page size=4096" not in detail
        ):
            raise ValueError(name)
        binaries[name] = {"arch": "arm64e", "sha256": d30.digest(p), "cdhash": trust[key]}
    return binaries


def main():
    os.umask(0o077)
    d30.check()
    prepare()
    toolchain()
    results = {}
    for name, command, expected in [
        ("floor", ["tools/test_floor.py"], ["4 passed; 0 failed"]),
        ("native", ["tools/native.py"], ["PASS arm64e ring"]),
        (
            "host",
            ["tools/host.py"],
            ["Turnip Adreno (TM) 690", "kernel objects live: 0", "PASS A690 1024", "PASS host-only CP init"],
        ),
        ("full-host", ["tools/probe.py", "host"], ["PASS host AIR -> metal2vulkan"]),
    ]:
        text = execute(name, sys.executable, "-B", *command)
        if any(x not in text for x in expected):
            raise ValueError(name + " missing result")
        results[name] = [l for l in text.splitlines() if any(x in l for x in expected)]
    platform_command = [sys.executable, "-B", "tools/platform_a690.py"]
    expected = ["PASS arm64e A690 platform"]
    if (R / ".local/firmware").is_dir():
        expected.extend(
            [
                "PASS cmd-db raw",
                "PASS SMMU walks",
                "PASS leased SMR reorder",
                "PASS IRQ phases",
                "PASS DRV2 simulated",
                "PASS host-only PAS13",
                "PASS both context banks",
                "PASS Huawei GMU/SQE/ZAP",
                "PASS MC0/SH0/ACV/MX",
                "PASS test peer only",
                "PASS isolated failures:",
            ]
        )
    else:
        platform_command.append("--compile-only")
        print("No local firmware. Platform tests skipped, compile only.", flush=True)
    output = execute("platform", *platform_command)
    if not all(line in output for line in expected):
        raise ValueError("platform checks incomplete")
    results["platform"] = [l for l in output.splitlines() if l.startswith("PASS ")]
    payload = mac_bundle()
    inventory = {}
    lib = X / "build/arm64e/libGaokunA690Ring.a"
    if read("lipo", "-archs", lib) != "arm64e":
        raise ValueError("ring architecture")
    inventory[lib.name] = d30.digest(lib)
    platform = lib.with_name("libGaokunA690Platform.a")
    inventory[platform.name] = d30.digest(platform)
    imported = audit_platform.audit() if (R / ".local/backups").is_dir() else None
    if (X / "libgcc_s.so.1").is_file():
        execute("probe-build", sys.executable, "-B", "tools/probe.py", "build")
        linux = X / "target/aarch64-unknown-linux-gnu/release/gk-turnip"
        if "ARM aarch64" not in read("file", linux):
            raise ValueError("wrong probe architecture")
        inventory[linux.name] = d30.digest(linux)
        output = execute("scratch", sys.executable, "-B", "tools/scratch.py", "build")
        if "PASS 67 PM4 packets" not in output:
            raise ValueError("scratch bounds check missing")
        results["scratch"] = output.splitlines()
        inventory["gk-msm-scratch"] = d30.digest(X / "gk-msm-scratch")
        relay = execute("relay-build", sys.executable, "-B", "tools/scratch.py", "relay-build")
        if "PASS 453 single-word mutations" not in relay:
            raise ValueError("relay command admission test missing")
        inventory["gk-msm-relay"] = d30.digest(X / "gk-msm-relay")
    pins = json.loads((S / "data/adreno-compiler-inputs.json").read_text())["mesa"]
    if read("git", "-C", X / ".cache/mesa-work", "rev-parse", "HEAD") != pins["commit"]:
        raise ValueError("Mesa source mismatch")
    obj = {
        "time": datetime.datetime.now().astimezone().isoformat(timespec="seconds"),
        "scope": "Local Mac only. IOKit and completion are simulated. No A690 pixels or macOS boot verified.",
        "mesa": pins["commit"],
        "platform_profile": d30.digest(R / "board/a690-live.json"),
        "d30_symbol_names": imported,
        "patches": {
            str(f.relative_to(R)): d30.digest(f) for f in sorted((R / "gpu").rglob("*.patch"))
        },
        "checks": results,
        "binaries": payload,
        "artifacts": inventory,
    }
    dest = R / "evidence/local.json"
    temp = dest.with_suffix(".tmp")
    temp.write_text(json.dumps(obj, indent=2) + "\n")
    temp.replace(dest)
    print("PASS local build and signed components. No EFI, no deployment.")


if __name__ == "__main__":
    main()
