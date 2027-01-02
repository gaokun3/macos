# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build the upstream Metal compiler for the standalone A690 application test."""
from __future__ import annotations

import hashlib
from pathlib import Path
import shutil
import subprocess
import tempfile
import tomllib
from concurrent.futures import ThreadPoolExecutor


def run(*args, **kwargs):
    subprocess.run(args, check=True, **kwargs)


def download(llvm, name, path):
    expected = llvm["sha256"][name]
    url = llvm["url"].format(name=name)
    target = path / url.split("/")[-1]
    if not target.is_file():
        with tempfile.TemporaryDirectory(dir=path) as tmp:
            archive = Path(tmp) / target.name
            run("curl", "-fLsS", "--retry", "3", "-o", archive, url)
            with archive.open("rb") as f:
                if hashlib.file_digest(f, "sha256").hexdigest() != expected:
                    raise ValueError(f"{name} SHA-256 mismatch")
            archive.rename(target)
    with target.open("rb") as f:
        if hashlib.file_digest(f, "sha256").hexdigest() != expected:
            raise ValueError(f"cached {target.name} is not the pinned archive")
    inputs = path / "llvm"
    inputs.mkdir(exist_ok=True)
    if not (inputs / name).exists():
        with tempfile.TemporaryDirectory(dir=inputs) as tmp:
            run("tar", "xf", target, "-C", tmp)
            (Path(tmp) / target.name.removesuffix(".tar.xz")).rename(inputs / name)


def build(base, out, code, compiler, mb):
    pins = tomllib.loads((base / "tm/pins/metal-compiler.lock.toml").read_text())["llvm"]
    with ThreadPoolExecutor(3) as pool:
        list(pool.map(lambda name: download(pins, name, out), pins["sha256"]))
    run("bash", code / "build-llvm.sh", out)
    objects = out / "objects"
    objects.mkdir(exist_ok=True)
    target = ["xcrun", "clang++", "-target", "arm64e-apple-macos27.0", "-fstack-protector-strong"]
    cc = [*target, "-std=c++20", "-O2", "-fno-rtti", "-fvisibility=hidden", "-Wall", "-Werror",
          *compiler.flags().splitlines(), "-isystem", out / "llvm/llvm/include",
          "-isystem", out / "libbuild/include"]

    def unit(path):
        obj = objects / (path.stem + ".o")
        run(*cc, "-c", path, "-o", obj)
        return obj

    with ThreadPoolExecutor(6) as pool:
        objs = list(pool.map(unit, sorted((base / "tm/compiler").glob("*.cpp"))))
    libs = [out / "libbuild/lib" / f"libLLVM{key}.a" for key in mb.LLVM_LIBRARIES]
    product = out / "libAdrenoCompiler.dylib"
    run(*target, "-dynamiclib", "-Wl,-dead_strip", "-Wl,-exported_symbol,_MTLCompiler*",
        "-Wl,-install_name,@rpath/libAdrenoCompiler.dylib", "-Wl,-x", "-o", product, *objs,
        out / "compiler/libturnip.a", *libs, "-lz")
    return product


def bundle(base, out, md, objects, backend, local, events, bridge, compiler):
    target = out / "TurnipMetal.bundle"
    contents = target / "Contents"
    resources = contents / "Resources"
    executable = contents / "MacOS/TurnipMetal"
    with tempfile.TemporaryDirectory(dir=out) as tmp:
        binary = Path(tmp) / "TurnipMetal"
        md.link([*objects, bridge, local, events], [backend, compiler], out / "frameworks", binary,
                "-S", "-rpath", "@loader_path/../Resources")
        if target.exists():
            shutil.rmtree(target)
        executable.parent.mkdir(parents=True)
        resources.mkdir()
        shutil.copy2(binary, executable)
    shutil.copyfile(base / "tm/driver/Info.plist", contents / "Info.plist")
    plugin = resources / "libAdrenoCompiler.dylib"
    shutil.copy2(compiler, plugin)
    (resources / "compiler.identity").write_bytes(md.compiler_identity(plugin))
    for image in (plugin, target):
        run("codesign", "-fs", "-", "--pagesize", "4096", image)
    run("codesign", "--verify", "--strict", "--deep", target)
