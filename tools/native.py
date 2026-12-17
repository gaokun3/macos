"""Build the isolated single-queue A690 object library against Apple's Kernel SDK headers."""

import os
import shutil
import tempfile
from pathlib import Path

from stack import R, X, read, run


def patch(dest):
    shutil.copytree(X / "src/Adreno740", dest, ignore=shutil.ignore_patterns(".git"))
    run("git", "apply", "--no-index", R / "gpu/native/a690-ring.patch", cwd=dest)


def build():
    os.umask(0o077)
    sdk = Path(read("xcrun", "--sdk", "macosx", "--show-sdk-path"))
    headers = sdk / "System/Library/Frameworks/Kernel.framework/Headers"
    pm4 = X / "kits/AdrenoPM4"
    dest = X / "build/arm64e"
    dest.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=X) as work:
        kit = Path(work) / "Adreno690"
        patch(kit)
        args = [
            "-target",
            "arm64e-apple-macos27.0",
            "-isysroot",
            sdk,
            "-O2",
            "-ffreestanding",
            "-mgeneral-regs-only",
            "-fstack-protector-strong",
            "-DKERNEL",
            "-DKERNEL_EXTENSION",
            "-I",
            kit,
            "-I",
            pm4,
            "-isystem",
            headers,
            "-Wall",
            "-Werror",
            "-Wno-unused-parameter",
            "-fno-common",
        ]
        objects = []
        for src in [
            pm4 / "AdrenoPM4.c",
            kit / "NativeAdrenoRing.cpp",
            kit / "NativeAdrenoPreempt.cpp",
        ]:
            extra = (
                ["-std=c++23", "-fno-rtti", "-fno-exceptions", "-fapple-kext"]
                if src.suffix == ".cpp"
                else ["-std=c11"]
            )
            obj = Path(work) / (src.stem + ".o")
            run("xcrun", "clang", *args, *extra, "-c", src, "-o", obj)
            objects.append(obj)
        archive = Path(work) / "libGaokunA690Ring.a"
        run("/opt/homebrew/opt/llvm/bin/llvm-ar", "--format=darwin", "rcsD", archive, *objects)
        if read("lipo", "-archs", archive) != "arm64e":
            raise ValueError("architecture")
        archive.replace(dest / archive.name)
        print("PASS arm64e ring and PM4 object library. No board initialization or active KMD.")


if __name__ == "__main__":
    build()
