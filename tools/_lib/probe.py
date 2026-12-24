"""Cross-compile a Linux ARM64 probe. Running it on a target requires a separate explicit run command."""

import argparse
import hashlib
import ipaddress
import os
import re
import subprocess as sp
import sys

import shlex
from d30 import HASH
from stack import M, Q, R, X, prepare, run, toolchain

BIN = X / "target/aarch64-unknown-linux-gnu/release/gk-turnip"
LIB = X / "libgcc_s.so.1"
# Check the existing p12 installation, without mounting any block devices.
GUARD = """set -eu
test "$(id -u)" != 0
test "$(findmnt -no SOURCE /)" = /dev/nvme0n1p12
test "$(lsblk -ndo PARTUUID /dev/nvme0n1p5)" = 2064b796-031c-422d-bafc-a331e5832d5c
test "$(tr -d '\\000' </sys/firmware/devicetree/base/model)" = 'Matebook E Go'
"""
# Read-only p5 mount snippet shared by journal pulling in device_install.py.
READ = """set -eu
dev=/dev/nvme0n1p5
test "$(findmnt -no SOURCE /)" = /dev/nvme0n1p12
test "$(lsblk -ndo PARTUUID "$dev")" = 2064b796-031c-422d-bafc-a331e5832d5c
test "$(lsblk -ndo LABEL "$dev")" = MAC27EFI
test "$(lsblk -ndo FSTYPE "$dev")" = vfat
test -z "$(lsblk -ndo MOUNTPOINTS "$dev")"
mount -t vfat -o ro,nosuid,nodev,noexec,umask=0077 "$dev" /mnt
trap 'umount /mnt' EXIT
test "$(findmnt -no SOURCE -M /mnt)" = "$dev"
findmnt -no OPTIONS -M /mnt | tr , '\\n' | grep -qx ro
test "$(stat -c %s /mnt/GK3LOG.BIN)" = 4194304
tar -C /mnt -cf - -- """ + shlex.join([*HASH, "GK3LOG.BIN"])


def ssh(ip):
    # Optional per-connection macOS interface selection. -B alone chooses
    # a source address and may still send the packets down a tunnel.
    interface = os.environ.get("GK3_SSH_IFACE")
    transport = []
    if interface:
        if sys.platform != "darwin" or not re.fullmatch(r"en[0-9]{1,3}", interface):
            raise ValueError("GK3_SSH_IFACE requires a Mac network interface like en0")
        transport = ["-o", f"ProxyCommand=/usr/bin/nc -4 -b {interface} -G 5 %h %p"]
    return [
        "ssh",
        *transport,
        "-T",
        "-o",
        "BatchMode=yes",
        "-o",
        "StrictHostKeyChecking=yes",
        "-o",
        "ForwardAgent=no",
        "-o",
        "ConnectTimeout=7",
        "cool@" + str(ipaddress.IPv4Address(ip)),
    ]


def syslib(ip):
    data = sp.check_output(
        ssh(ip) + [GUARD + "cat /usr/lib/aarch64-linux-gnu/libgcc_s.so.1"], timeout=30
    )
    if not data.startswith(b"\x7fELF\x02") or data[18:20] != b"\xb7\x00":
        raise ValueError("wrong libgcc_s")
    LIB.write_bytes(data)


def build(host=False):
    toolchain()
    if not host and not LIB.exists():
        raise SystemExit(
            "Run tools/_lib/probe.py syslib HOST or supply .build/libgcc_s.so.1 for aarch64-linux-gnu."
        )
    if (
        not host
        and hashlib.sha256(LIB.read_bytes()).hexdigest()
        != "0fa5d0db8431030f48456584b99f53ede3d2bc640618415ddef4af2ccecb6942"
    ):
        raise ValueError("Ubuntu libgcc_s.so.1 differs from the recorded p12 toolchain")
    if not host and not (X / "zig/ziglang/zig").exists():
        run(sys.executable, "-m", "pip", "install", "--target", X / "zig", "ziglang==0.14.1")
    app = X / ("host-bridge" if host else "probe")
    app.mkdir(exist_ok=True)
    for src in (M / "bridge").glob("*.rs"):
        (app / src.name).write_bytes(src.read_bytes())
    orig = (M / "bridge/NativeMetalBridge.rs").read_text()
    src = orig.split("/// The IOSurface path without an IOSurface:")[0]
    if "fn render(" not in src or "fn import(" in src or src.count("const SIDE: u64 = 8;") != 1:
        raise ValueError("bridge drift")
    src = src.replace("const SIDE: u64 = 8;", "const SIDE: u64 = 64;")
    src += orig[orig.index("pub fn air_slice(") :].split("\n}\n", 1)[0] + "\n}\n"
    if host:
        # A host CP never produces pixels. End at a real command-buffer commit
        # and observe the IOKit fixture's counter instead of accepting stale bytes.
        start = src.index("fn compute(")
        cut = src.index("    let contents = output.contents()", start)
        draw = src.index("fn draw_quad(", cut)
        stop = src.index("/// Texels off", draw)
        src = (
            src[:start]
            + src[start:cut]
            .replace("fn compute(", "fn submit_compute(")
            .replace("Result<u32, String>", "Result<(), String>")
            + "    Ok(())\n}\n"
            + src[draw:stop]
            + src[src.index("pub fn air_slice(") :]
        )
    probe_src = R / ("tests/bridge_host.rs" if host else "gpu/turnip_probe.rs")
    if not probe_src.is_file():
        raise FileNotFoundError(f"missing probe source: {probe_src}")
    (app / "main.rs").write_text(src + probe_src.read_text())
    (app / "Cargo.toml").write_text(f'''[package]
name="gk-turnip"
version="0.1.0"
edition="2024"
[workspace]
[[bin]]
name="gk-turnip"
path="main.rs"
[dependencies]
metal2vulkan={{path="{Q}/crates/metal2vulkan",features=["ash"]}}
metal2vulkan-runtime={{path="{Q}/crates/metal2vulkan-runtime"}}
libc="0.2"
sha2="0.10"
[profile.release]
opt-level=2
strip="symbols"
''')
    link = X / "aarch64-linux-gnu-gcc"
    link.write_text(f"""#!{sys.executable}
import sys,os
zig={str(X / "zig/ziglang/zig")!r}
# Zig does not implement the A53 workaround. The tablet has only Cortex-A78C and X1C.
args=[a for a in sys.argv[1:] if a not in ('-Wl,--fix-cortex-a53-843419','-lgcc_s')]
os.execv(zig,[zig,'cc','-target','aarch64-linux-gnu.2.31',*args,{str(LIB)!r}])
""")
    link.chmod(0o700)
    env = {
        **os.environ,
        "CARGO_TARGET_AARCH64_UNKNOWN_LINUX_GNU_LINKER": str(link),
        "ZIG_GLOBAL_CACHE_DIR": str(X / "zig-cache"),
        "CARGO_TARGET_DIR": str(X / "target"),
        "NMB_RUNTIME_ID": "gk3-87a869f7-a6xx-headless",
    }
    for key, name in [
        ("FIXTURE", "runtime_examples"),
        ("YCBCR", "ycbcr_convert"),
        ("SCANOUT", "scanout_convert"),
        ("FC", "function_constant"),
    ]:
        env["NMB_" + key + "_AIR"] = str(X / "build/adreno-metal-bridge" / (name + ".air"))
    triple = "aarch64-apple-darwin" if host else "aarch64-unknown-linux-gnu"
    run("cargo", "+1.98.0", "build", "--target", triple, "--release", "-j", "6", env=env, cwd=app)
    if host:
        import tempfile

        with tempfile.TemporaryDirectory(dir=X) as d:
            env.pop("TU_DARWIN_SERVICE", None)
            env["DYLD_INSERT_LIBRARIES"] = str(X / "build/turnip-darwin-host/libhostiokit.dylib")
            run(
                X / "target" / triple / "release/gk-turnip",
                X / "build/mesa-tu/src/freedreno/vulkan/libvulkan_freedreno.dylib",
                cwd=d,
                env=env,
                timeout=90,
            )


def test(ip, panel=False):
    data = BIN.read_bytes()
    h = hashlib.sha256(data).hexdigest()
    cmd = (
        GUARD
        + """
test "$(findmnt -T /tmp -no FSTYPE)" = tmpfs
test -r /dev/dri/renderD128 && test -w /dev/dri/renderD128 || { echo 'Log in to the Ubuntu desktop first' >&2; exit 1; }
test -f /usr/share/vulkan/icd.d/freedreno_icd.json
umask 077
work=$(mktemp -d /tmp/gk-air.XXXXXXXX)
trap 'cd /; rm -rf -- "$work"' EXIT
cd "$work"
ulimit -c 0
cat >probe
printf '%s  probe\\n' 'BINARY_HASH' | sha256sum -c -
chmod 700 probe
export HOME="$PWD" TMPDIR="$PWD" XDG_CACHE_HOME="$PWD" XDG_CONFIG_HOME="$PWD"
export VK_DRIVER_FILES=/usr/share/vulkan/icd.d/freedreno_icd.json
export VK_ICD_FILENAMES="$VK_DRIVER_FILES"
export VK_LOADER_LAYERS_DISABLE='~implicit~'
timeout -k 3 70 ./probe PANEL_ARG
""".replace("BINARY_HASH", h).replace("PANEL_ARG", "--panel" if panel else "")
    )
    result = sp.run(ssh(ip) + [cmd], check=False, input=data, stdout=sp.PIPE, timeout=110)
    print(result.stdout.decode(errors="replace"), flush=True)
    if panel and b"frames=32 pixels=131072000 mismatches=0" not in result.stdout:
        raise SystemExit("No confirmed panel-size readback")
    if result.returncode or b"PASS A690 Metal AIR -> SPIR-V -> Mesa Turnip" not in result.stdout:
        raise SystemExit("No confirmed GPU result")


if __name__ == "__main__":
    os.umask(0o077)
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("action", choices=["build", "run", "panel", "syslib", "host"])
    parser.add_argument("ip", nargs="?")
    args = parser.parse_args()
    if args.action in ("build", "host"):
        if args.ip:
            parser.error("build takes no host")
        prepare()
        build(args.action == "host")
    elif not args.ip:
        parser.error("a host address is required")
    else:
        if args.action == "syslib":
            syslib(args.ip)
        else:
            test(args.ip, panel=args.action == "panel")
