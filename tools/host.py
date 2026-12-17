"""Check the A690 command path against Mesa's Darwin transport on a Mac. No device writes."""

import os
import sys
import tempfile
from pathlib import Path

from native import cp_includes, patch
from stack import R, S, X, run


def change(code, a, b):
    if code.count(a) != 1:
        raise RuntimeError("unexpected reference: " + a)
    return code.replace(a, b)


def main():
    os.umask(0o077)
    if not (X / "build/mesa-tu/src/freedreno/vulkan/libvulkan_freedreno.dylib").exists():
        run(X / ".cache/mesa-venv/bin/python", S / "build-turnip-darwin.py", "--target", "host")
    with tempfile.TemporaryDirectory(dir=X) as t:
        kit = Path(t) / "Adreno690"
        patch(kit)
        src = kit / "tests/hostsim/host_gpu_service.cpp"
        # 31-bit host fixture only. Reserve the low GiB for kernel buffers.
        src.write_text(
            change(
                src.read_text(),
                "0x43050a01u,3u<<20,0x1000000ull,0x1fffffffff000ull,0x20000000ull,0x60000000ull",
                "0x06090000u,4u<<20,0ull,0x1fffffffff000ull,0x40000000ull,0x40000000ull",
            )
        )
        script = (
            (S / "check-turnip-darwin-host.py")
            .read_text()
            .split("# Keep a software ring fence pending")[0]
        )
        for a, b in [
            ("kit = ROOT / 'drivers/Adreno740'", "kit = Path(" + repr(str(kit)) + ")"),
            ("'/opt/homebrew/include'", "ROOT / '.cache/mesa-work/include'"),
            ("'kern/task.h']", "'kern/task.h', 'sys/resource_private.h']"),
            (
                "for name in ['NativeAdrenoMemory',",
                "for name in ['NativeAdrenoPool','NativeAdrenoPreempt','tests/HostKernelHooks','NativeAdrenoMemory',",
            ),
            ("out / (name + '.o')", "out / (Path(name).name + '.o')"),
        ]:
            script = change(script, a, b)
        test = S / "gaokun_host_check.py"
        test.write_text(script)
        run(sys.executable, test)
        out = X / "build/turnip-darwin-host"
        text = (out / "smoke.log").read_text()
        if (
            "Adreno (TM) 690" not in text
            or "mismatches: 0" not in text
            or "device destroyed, kernel objects live: 0" not in text
        ):
            raise RuntimeError("incomplete host transport test")
        # Link the very same patched implementation into the packet/negative tests.
        run(
            "xcrun",
            "clang++",
            "-std=c++23",
            "-O1",
            "-Wall",
            "-Wextra",
            "-Wno-unused-parameter",
            "-fsanitize=address,undefined",
            "-fno-sanitize-recover=all",
            "-I",
            out / "host-include",
            "-I",
            kit / "tests",
            "-I",
            kit,
            "-I",
            X / "kits/AdrenoPM4",
            *cp_includes(Path(t)),
            kit / "NativeAdrenoCpInit.cpp",
            R / "gpu/native/GaokunCp.cpp",
            R / "gpu/native/GaokunGx.cpp",
            R / "tests/cp.cpp",
            kit / "NativeAdrenoRing.cpp",
            kit / "NativeAdrenoPreempt.cpp",
            out / "AdrenoPM4.o",
            R / "tests/ring.cpp",
            "-o",
            out / "gk-ring",
        )
        run(out / "gk-ring")


if __name__ == "__main__":
    main()
