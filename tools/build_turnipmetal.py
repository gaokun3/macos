#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build the independent A690 TurnipMetal probes on Apple Silicon. Never deploy."""
from pathlib import Path
import hashlib
from _lib import turnip_compiler
import importlib.util
import os
import platform
import shutil
import subprocess
import tempfile
import tomllib

from _lib.toolchain import bison_tool, llvm_tool

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / ".build" / "turnipmetal"
CODE = ROOT / "gpu/turnipmetal"
UPSTREAM = "https://github.com/yzddmr6/TurnipMetal.git"
REV = "0ed185c6b13607e8f5697b3bb485465b33c7b031"
MESA = "410402205e4a54f6b596f30afbfa48903b2a574b"
SAN = ["-fsanitize=address,undefined", "-fno-sanitize-recover=all"]


def run(*args, **kwargs):
    subprocess.run(args, check=True, **kwargs)


def checkout(name, url, rev):
    repo = OUT / "cache" / name
    if not (repo / ".git").is_dir():
        run("git", "init", "-q", repo)
    if subprocess.run(["git", "-C", repo, "cat-file", "-e", rev + "^{commit}"],
                      stderr=subprocess.DEVNULL).returncode:
        run("git", "-C", repo, "fetch", "-q", "--depth=1", url, rev)
    return repo


def export(repo, rev, path):
    path.mkdir(parents=True)
    with subprocess.Popen(["git", "-C", repo, "archive", rev], stdout=subprocess.PIPE) as proc:
        run("tar", "-xf", "-", "-C", path, stdin=proc.stdout)
        if proc.wait():
            raise RuntimeError(f"cannot export {rev}")


def prepare():
    native = tomllib.loads((ROOT / "pins/sources.lock.toml").read_text())["upstream"]["UniXNU/Adreno740"]
    # Immutable input tree; keep local edits out of the vendored sources.
    patches = [CODE / name for name in ("a690.patch", "sdk27.patch", "packets.patch", "router.patch", "imports.patch", "batch.patch")]
    mesa_patches = [CODE / "color-pass.patch", CODE / "primary.patch"]
    stamp = hashlib.sha256(b"".join(f.read_bytes() for f in [*patches, *mesa_patches, CODE / "Batch.h"])).hexdigest()[:12]
    base = OUT / f"source-{REV[:10]}-{native['commit'][:10]}-{stamp}"
    if base.exists():
        return base
    with tempfile.TemporaryDirectory(dir=OUT) as name:
        stage = Path(name) / "stage"
        tm, mesa = stage / "tm", stage / "mesa"
        export(checkout("turnip", UPSTREAM, REV), REV, tm)
        pin = tomllib.loads((tm / "pins/mesa.lock.toml").read_text())["source"]
        if pin["commit"] != MESA:
            raise RuntimeError("TurnipMetal Mesa pin mismatch")
        export(checkout("mesa", pin["url"], MESA), MESA, mesa)
        abi = checkout("abi", native["url"], native["commit"])
        (stage / "NativeAdrenoABI.h").write_bytes(subprocess.check_output(
            ["git", "-C", abi, "show", native["commit"] + ":NativeAdrenoABI.h"]))
        # A private Git root keeps git apply independent of the parent worktree.
        run("git", "init", "-q", mesa)
        for patch in (tm / "mesa/series").read_text().splitlines():
            if patch and not patch.startswith("#"):
                run("git", "-C", mesa, "apply", "--whitespace=nowarn", tm / "mesa" / patch)
        for patch in mesa_patches:
            run("git", "-C", mesa, "apply", patch)
        run("git", "init", "-q", tm)
        for patch in patches:
            run("git", "-C", tm, "apply", patch)
        shutil.copy2(CODE / "Batch.h", tm / "backend")
        darwin = mesa / "src/freedreno/vulkan/darwin"
        shutil.copytree(tm / "backend", darwin / "backend")
        shutil.copy2(tm / "gpu_abi.h", darwin / "backend")
        for header in ("shader_abi.h", "nir_commands.h"):
            shutil.copy2(tm / header, darwin)
        stage.rename(base)
    return base


def build_backend(base):
    path = base / "tm/tools/metal_backend.py"
    spec = importlib.util.spec_from_file_location("tm_backend", path)
    mb = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mb)
    if mb.GENERATION != "<A6XX>":
        raise RuntimeError("wrong Turnip generation")

    def build(folder, options, archive, vk, cross=None):
        b = mb.Build(base / "mesa", OUT / folder, [*options, "buildtype=release", "b_ndebug=true"], jobs="8", cross=cross)
        # The macOS host produces Mach-O objects, including the leading underscore.
        b.nm, b.ar, b.prefix = llvm_tool("llvm-nm"), llvm_tool("llvm-ar"), "_"
        lib = b.archive(OUT / archive, vulkan=vk)
        return b, lib

    host, lib = build("host", ["freedreno-kmds=wsl"], "compiler/libturnip.a", False)
    header = mb.builtin_shaders(host, lib, OUT)
    _, driver = build("driver", ["freedreno-kmds=darwin", f"turnip-builtin-shaders={header}"],
                      "lib/libadreno.a", True)
    wrappers = (driver.parent / "generated/vulkan.cc").read_text()
    for symbol in ("tu_EndCommandBuffer", "tu_CmdFillBuffer", "tu_CmdClearAttachments"):
        if symbol + "<A6XX>" not in wrappers:
            raise RuntimeError("missing A6XX specialization " + symbol)
    cross = OUT / "arm64e.ini"
    sdk = subprocess.check_output(["xcrun", "--sdk", "macosx", "--show-sdk-path"], text=True).strip()
    flags = ["-target", "arm64e-apple-macos27.0", "-isysroot", sdk]
    settings = ("[binaries]\nc = ['xcrun','clang']\ncpp = ['xcrun','clang++']\nobjc = ['xcrun','clang']\n"
                "ar = ['xcrun','ar']\npkg-config = '/usr/bin/false'\n[host_machine]\nsystem = 'darwin'\n"
                "cpu_family = 'aarch64'\ncpu = 'arm64'\nendian = 'little'\n[properties]\n"
                "needs_exe_wrapper = true\n[built-in options]\n")
    for language in ("c", "cpp", "objc"):
        settings += f"{language}_args = {flags!r}\n{language}_link_args = {flags!r}\n"
    if not cross.exists() or cross.read_text() != settings:
        cross.write_text(settings)
    _, backend = build("arm64e", ["freedreno-kmds=darwin", f"turnip-builtin-shaders={header}"],
                       "arm-lib/libadreno.a", True, cross)
    compiler, _ = build("phase2/arm-mesa", ["freedreno-kmds=wsl"],
                        "phase2/compiler/libturnip.a", False, cross)
    return driver, backend, compiler


def link_frontend(base, backend, compiler):
    # Build isolated bundles only. Never register or deploy them automatically.
    path = base / "tm/tools/metal_driver.py"
    spec = importlib.util.spec_from_file_location("tm_driver", path)
    md = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(md)
    md.SDK = Path(subprocess.check_output(["xcrun", "--sdk", "macosx", "--show-sdk-path"], text=True).strip())
    md.SDK_VERSION = subprocess.check_output(["xcrun", "--sdk", "macosx", "--show-sdk-version"], text=True).strip()
    md.LLVM = Path(subprocess.check_output(["xcrun", "-f", "clang++"], text=True).strip()).parent
    md.LD = subprocess.check_output(["xcrun", "-f", "ld"], text=True).strip()
    md.DEPLOYMENT = "27.0"
    md.FLAGS[1] = "arm64e-apple-macos27.0"
    md.FLAGS[3] = md.SDK
    # Keep SDK 27 deprecation diagnostics visible. Types and all other warnings stay fatal.
    md.FLAGS.append("-Wno-error=deprecated-declarations")
    objs = md.compile_units(base / "mesa/include", OUT / "front/obj")
    spec = importlib.util.spec_from_file_location("tm_compiler", base / "tm/tools/metal_compiler.py")
    mc = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mc)
    app = OUT / "phase2"
    lib = turnip_compiler.build(base, app, CODE, compiler, mc)
    local, shared = app/"local.o", app/"events.o"
    for obj,name in ((local,"LocalCompiler.mm"),(shared,"SharedEvents.mm")):
        run("xcrun","clang++",*md.FLAGS,"-iquote",base/"tm/driver","-isystem",base/"mesa/include",
            "-c",CODE/name,"-o",obj)
    run("xcrun","clang++","-std=c++20","-target",md.FLAGS[1],"-Wall","-Werror","-O2","-fobjc-arc",
        "-framework","Metal","-framework","Foundation","-framework","IOKit","-framework","IOSurface",
        CODE/"MetalApp.mm","-o",app/"metal-app")
    run("codesign","-fs","-",app/"metal-app")
    for mode,defines in [("test",["-DGKTM_HOST"]),("run",["-DGKTM_SUBMIT"]),
                         ("desktop",["-DGKTM_SUBMIT","-DGKTM_DESKTOP"])]:
        folder=app/mode
        folder.mkdir(exist_ok=True)
        adapter=folder/"Bridge.o"
        run("xcrun","clang++","-target",md.FLAGS[1],"-std=c++20","-O2","-iquote",base,
            "-iquote",base/"tm","-iquote",base/"tm/backend","-iquote",base/"tm/kernel/ArmSmmu4K","-DGKTM_EVENTS",*defines,
            "-c",CODE/"Bridge.cpp","-o",adapter)
        turnip_compiler.bundle(base,folder,md,objs,backend,local,shared,adapter,lib)
        shutil.copy2(app/"metal-app",folder/"metal-app")
    for case in ("blit","compile","compute","graphics","triangle","surface","events","desktop","layers","passes","feedback","reload","wide","queue-burst"):
        out=subprocess.check_output(["./metal-app",case],cwd=app/"test",text=True,timeout=45)
        expected="Metal result "+case+"=0" if case in ("compile","graphics") else "PASS record-only"
        if expected not in out:
            raise RuntimeError("missing verification in "+case)
        print("PASS host Metal "+case)


def compile_tests(base, driver):
    flags = ["xcrun", "clang++", "-std=c++20", "-O2", "-g", "-Wall", "-Wextra", "-Werror",
             "-Wno-missing-field-initializers", "-iquote", base, "-iquote", base / "tm",
             "-iquote", base / "tm/backend", "-isystem", base / "mesa/include"]
    run(*flags, *SAN, CODE / "Tests.cpp", "-o", OUT / "bounds")
    run(OUT / "bounds")
    run(*flags, *SAN, CODE / "TestTimeline.cpp", "-o", OUT / "timeline")
    run(OUT / "timeline")
    run(*flags, *SAN, "-iquote", base/"tm/kernel/ArmSmmu4K", CODE/"TestScheduler.cpp", "-o", OUT/"schedule")
    run(OUT / "schedule", timeout=15)
    for name, opts in [("query", []), ("offline", []), ("transfer", ["-DGKTM_SUBMIT"]),
                       ("image", ["-DGKTM_SUBMIT", "-DGKTM_IMAGE"])]:
        if name == "query":
            src = [CODE / "Query.cpp"]
        else:
            src = [CODE / "Bridge.cpp", CODE / "Smoke.cpp", driver]
        cmd = [*flags, *src, "-Wl,-dead_strip", "-framework", "IOKit", "-framework", "CoreFoundation", "-framework", "IOSurface", "-lz"]
        if opts:
            host = OUT / ("host-" + name)
            run(*cmd, *SAN, "-DGKTM_HOST", *opts[1:], "-o", host)
            run(host)
        binary = OUT / name
        run(*cmd, *opts, "-o", binary)
        run("codesign", "-fs", "-", binary)
        run("codesign", "--verify", "--strict", binary)
        print(name, hashlib.sha256(binary.read_bytes()).hexdigest(), flush=True)


def main():
    if platform.system() != "Darwin" or platform.machine() != "arm64":
        raise SystemExit("Apple Silicon macOS host required for the Darwin smoke tests")
    OUT.mkdir(exist_ok=True, parents=True)
    os.environ.update(CC="clang", CXX="clang++", PKG_CONFIG="/usr/bin/false",
                      PATH=str(bison_tool().parent) + os.pathsep + os.environ["PATH"],
                      CPPFLAGS="-isysroot " + subprocess.check_output(
                          ["xcrun", "--sdk", "macosx", "--show-sdk-path"], text=True).strip())
    base = prepare()
    # The upstream Meson cache otherwise keys only on flags, not on source paths.
    os.environ["TOOLCHAIN"] = "|".join([
        str(base), subprocess.check_output(["xcrun", "clang", "--version"], text=True).splitlines()[0],
        subprocess.check_output(["xcrun", "--sdk", "macosx", "--show-sdk-version"], text=True).strip(),
    ])
    driver, backend, compiler = build_backend(base)
    compile_tests(base, driver)
    link_frontend(base, backend, compiler)


if __name__ == "__main__":
    main()
