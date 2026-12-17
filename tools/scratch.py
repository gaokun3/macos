"""Build and audit the single-page A690 test. Only 'run IP' uses p12."""

import argparse
import hashlib
import os
import subprocess as sp
import tempfile
from pathlib import Path

from probe import GUARD, ssh
from stack import R, X, run

PM4 = X / "kits/AdrenoPM4"
BIN = X / "gk-msm-scratch"
RELAY_BIN = X / "gk-msm-relay"


def kernel(irq_vm=False, provider_vm=False, relay_vm=False):
    """Link a private GPU experiment, then restore the previously validated kernel."""
    import json

    import rebuild
    from d30 import digest, require

    if any(k.startswith("GK3_") and v == "1" for k, v in os.environ.items()):
        raise SystemExit("Use a base build without VM overrides")
    if relay_vm:
        os.environ["GK3_RELAY_VM"] = "1"
    if provider_vm:
        os.environ["GK3_PROVIDER_VM"] = "1"
    if irq_vm:
        os.environ["GK3_IRQ_VM"] = "1"
    reference = rebuild.inspect_kernel()["sha256"]
    root = rebuild.C / "gpu-cp"
    root.mkdir(exist_ok=True)
    saved = root / "baseline"
    active = rebuild.KERNEL.parent
    require(not saved.exists(), "An earlier build retained a baseline")
    active.rename(saved)
    try:
        rebuild.kernel()
        data = rebuild.inspect_kernel()
        table = sp.check_output(
            [
                "/opt/homebrew/opt/llvm/bin/llvm-nm",
                "--defined-only",
                "--demangle",
                rebuild.KERNEL,
            ],
            text=True,
        )
        funcs = [
            "auditTables",
            "startProvider",
            "attachBoard",
            "syncOwned",
            "armEvents",
            "attachResident",
            "startHardware",
            "startKit",
            "voteRsc",
            "configureGx",
            "authenticate",
            "startCp",
        ]
        data["relay_vm"] = "gaokun_relay_state" in table
        require(data["relay_vm"] == relay_vm, "unexpected relay test code")
        data["provider_vm"] = "gaokun::exerciseProvider(" in table
        require(data["provider_vm"] == provider_vm, "unexpected provider test code")
        data["irq_vm"] = "gaokun_irq_sample" in table
        require(data["irq_vm"] == irq_vm, "unexpected VM test code")
        data["gpu_functions"] = {}
        for func in funcs:
            # llvm-nm labels regular object text T but MH_FILESET symbols
            # in subimages can be S. Match external definitions, not refs.
            symbol = "gaokun::" + func + "("
            matches = [
                fields[0]
                for row in table.splitlines()
                if len(fields := row.split(None, 2)) == 3
                and fields[1] in ("T", "S")
                and fields[2].startswith(symbol)
            ]
            require(len(matches) == 1, "missing or ambiguous " + func)
            data["gpu_functions"][func] = matches[0]
        dest = root / data["sha256"]
        if not dest.exists():
            active.rename(dest)
        require(digest(dest / "kernel.macho") == data["sha256"], "wrong experiment")
    finally:
        if active.exists():
            with tempfile.TemporaryDirectory(dir=root) as tmp:
                active.rename(Path(tmp) / "scratch")
        saved.rename(active)
    require(digest(rebuild.KERNEL) == reference, "baseline changed")
    data["preserved_kernel"] = reference
    data["scope"] = (
        "Local XNU prelink only. No hardware lease, no activation, no install."
    )
    (dest / "gpu-report.json").write_text(json.dumps(data, indent=2) + "\n")
    print("PASS isolated XNU link and baseline preservation", dest)


def xnu():
    """Reuse XNU compile records without replacing any boot-tested archives."""
    from kernel_board import entry
    from rebuild import T, Z

    if not (T / "build/xnu/ios-obj").is_dir():
        raise SystemExit("XNU compiler records missing, run make kernel first")
    if any(k.startswith("GK3_") and v == "1" for k, v in os.environ.items()):
        raise SystemExit("Use the base kernel environment without GK3_* overrides")
    os.environ["UNIXNU_DEVICE"] = str(Z)
    with tempfile.TemporaryDirectory(dir=X) as tmp:
        work = Path(tmp)
        (work / "build").mkdir()
        for name in (".cache", "build/xnu"):
            (work / name).symlink_to(T / name, target_is_directory=True)
        entry(work)
        lib = work / "build/gaokun3/libGaokunA690Ring.a"
        symbols = sp.check_output(
            ["/opt/homebrew/opt/llvm/bin/llvm-nm", "--defined-only", "--demangle", lib],
            text=True,
        )
        for symbol in (
            "gaokun::startCp(",
            "NativeAdrenoCpInit::run(",
            "gaokun::startHardware(",
            "gaokun::configureGx(",
        ):
            if not any(" T " + symbol in line for line in symbols.splitlines()):
                raise SystemExit("Missing XNU ring definition " + symbol)
        print("PASS arm64e.kernel CP objects, no kernel install or startup")


def build(relay=False):
    inc = ["-I", PM4, "-I", R / "gpu/native", "-std=c11", "-Wall", "-Wextra", "-Werror"]
    pm4 = PM4 / "AdrenoPM4.c"
    test = X / "check-scratch"
    run(
        "xcrun",
        "clang",
        *inc,
        "-fsanitize=address,undefined",
        "-fno-sanitize-recover=all",
        R / "tests/scratch.c",
        pm4,
        "-o",
        test,
    )
    run(test)
    run(
        X / "zig/ziglang/zig",
        "cc",
        "-target",
        "aarch64-linux-musl",
        "-static",
        *inc,
        "-O2",
        "-isystem",
        X / ".cache/mesa-work/include/drm-uapi",
        "-I", R / "tests", f"-DGK_RELAY_TEST={int(relay)}",
        R / "gpu/msm_scratch.c",
        pm4,
        "-o",
        RELAY_BIN if relay else BIN,
        env={**os.environ, "ZIG_GLOBAL_CACHE_DIR": str(X / "zig-cache")},
    )


def test(ip):
    data = BIN.read_bytes()
    digest = hashlib.sha256(data).hexdigest()
    print("msm_scratch sha256", digest, flush=True)
    command = (
        GUARD
        + """
test "$(findmnt -T /tmp -no FSTYPE)" = tmpfs
test -w /dev/dri/renderD128
test -r /dev/dri/renderD128
test -z "$(lsblk -ndo MOUNTPOINTS /dev/nvme0n1p5)"
boot=$(cat /proc/sys/kernel/random/boot_id)
uname -r
umask 077
work=$(mktemp -d /tmp/gk-pm4.XXXXXXXX)
trap 'rm -rf -- "$work"' EXIT
ulimit -c 0
cat >"$work/test"
printf '%s  %s\\n' 'BINARY_HASH' "$work/test" | sha256sum -c --status -
chmod 700 "$work/test"
timeout -k 2 10 "$work/test"
test "$boot" = "$(cat /proc/sys/kernel/random/boot_id)"
test -z "$(lsblk -ndo MOUNTPOINTS /dev/nvme0n1p5)"
echo 'p12 boot unchanged, p5 unmounted'
""".replace("BINARY_HASH", digest)
    )
    res = sp.run(
        ssh(ip) + [command], input=data, stdout=sp.PIPE, timeout=40, check=False
    )
    print(res.stdout.decode(errors="replace"), end="")
    if (
        res.returncode
        or b"PASS A690 PM4" not in res.stdout
        or b"p12 boot unchanged" not in res.stdout
    ):
        raise SystemExit("No verified A690 completion")


if __name__ == "__main__":
    os.umask(0o077)
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("action", choices=["build", "relay-build", "run", "xnu", "kernel", "irq-kernel", "provider-kernel", "relay-kernel"])
    p.add_argument("ip", nargs="?")
    a = p.parse_args()
    if (a.action == "run") != bool(a.ip):
        p.error("only run takes a required IP address")
    if a.action in ("kernel", "irq-kernel", "provider-kernel", "relay-kernel"):
        kernel(irq_vm=a.action == "irq-kernel", provider_vm=a.action == "provider-kernel", relay_vm=a.action=="relay-kernel")
    elif a.action == "xnu":
        xnu()
    else:
        build(relay=a.action=="relay-build")
        if a.ip:
            test(a.ip)
