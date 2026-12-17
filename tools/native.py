"""Build the isolated single-queue A690 object library against Apple's Kernel SDK headers."""

import os
import shutil
import tempfile
from pathlib import Path

import platform_a690 as a690
from stack import R, X, read, run


def patch(dest):
    shutil.copytree(X / "src/Adreno740", dest, ignore=shutil.ignore_patterns(".git"))
    run("git", "apply", "--no-index", R / "gpu/native/a690-ring.patch", cwd=dest)
    # Select the pinned A6xx CP_ME_INIT path with the native single-queue ring.
    for ext in (".h", ".cpp"):
        name = "NativeAdrenoCpInit" + ext
        shutil.copyfile(X / "src/Adreno650" / name, dest / name)


def cp_includes(work):
    a690.port(work)
    return ["-I" + str(p) for p in (work, a690.GPU, a690.KIT, a690.MMU, a690.QCOM)]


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
            *cp_includes(Path(work)),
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
            kit / "NativeAdrenoCpInit.cpp",
            a690.GPU / "GaokunCp.cpp",
            a690.GPU / "GaokunGx.cpp",
            a690.GPU / "GaokunLaunch.cpp",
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
        print("PASS arm64e ring, A6xx CP init and scratch submit. No hardware activation.")


if __name__ == "__main__":
    build()
