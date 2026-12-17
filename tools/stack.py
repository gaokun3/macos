"""Build from pinned sources in .build only. Never contacts the tablet."""

import argparse
import json
import os
import shutil
import subprocess as sp
import sys
from pathlib import Path

R = Path(__file__).resolve().parents[1]
X = R / ".build"
U = X / "src/UniXNU"
M = X / "src/AdrenoMetal"
Q = X / "src/metal2vulkan"
S = X / "scripts"
PATCHES = [R / "gpu/patches" / n for n in ["0015-pipa-a6xx.patch", "0016-headless-clocks.patch"]]


def run(*cmd, cwd=X, **kwargs):
    sp.run(cmd, cwd=cwd, check=True, **kwargs)


def read(*cmd):
    return sp.check_output(cmd, text=True).strip()


def ensure_source(name, rev):
    p = X / "src" / name.split("/")[1]
    if not (p / ".git").is_dir():
        p.mkdir(parents=True, exist_ok=True)
        run("git", "init", "-q", p)
        run("git", "-C", p, "remote", "add", "origin", "https://github.com/" + name + ".git")
    if sp.run(
        ["git", "-C", p, "rev-parse", "--verify", "HEAD"], check=False, capture_output=True
    ).returncode:
        run("git", "-C", p, "fetch", "-q", "--depth=1", "origin", rev)
        run("git", "-C", p, "checkout", "-q", "--detach", rev)
    if read("git", "-C", p, "rev-parse", "HEAD") != rev:
        raise ValueError("pin mismatch " + name)
    if p != Q and read("git", "-C", p, "diff", "HEAD", "--name-only"):
        raise ValueError("changed source " + name)


def link(path, target):
    path.parent.mkdir(parents=True, exist_ok=True)
    if not path.exists() and not path.is_symlink():
        path.symlink_to(target, target_is_directory=True)
    if path.resolve() != target.resolve():
        raise ValueError("wrong checkout " + str(path))


def tools():
    X.mkdir(parents=True, exist_ok=True)
    pins = json.loads((R / "sources.json").read_text())
    for repo, rev in pins.items():
        ensure_source(repo, rev)
    run(
        "git",
        "-C",
        U,
        "submodule",
        "update",
        "--init",
        "--depth=1",
        "--",
        "kits/AdrenoFirmware",
        "kits/AdrenoPM4",
        "kits/ArmSmmu4K",
    )
    if not S.is_dir():
        shutil.copytree(U / "scripts", S, ignore=shutil.ignore_patterns("__pycache__"))
    for name in ["Adreno740", "AdrenoMetal", "GopFramebuffer"]:
        link(X / "drivers" / name, X / "src" / name)
    for name in ["kits", "patches"]:
        link(X / name, U / name)
    link(X / ".cache/gpu-reference/metal2vulkan", Q)
    # Keep the upstream prefix-tree checks and cache key. Register our patches as two more steps.
    target = S / "build-adreno-metal-bridge.py"
    source = (U / "scripts" / target.name).read_text()
    if source.count("def git_tree(") != 1:
        raise ValueError("patch interface changed")
    target.write_text(
        source.replace(
            "def git_tree(",
            "PATCHES.extend([Path(p) for p in "
            + repr(list(map(str, PATCHES)))
            + "])\n\ndef git_tree(",
        )
    )
    shader = S / "gen-turnip-smoke-shaders.py"
    if not shutil.which("glslc"):
        shader.write_text(
            (U / "scripts" / shader.name)
            .read_text()
            .replace(
                "['glslc', '--target-env=vulkan1.1', '-O', str(source), '-o', str(spv)]",
                "['glslangValidator','-V','--target-env','vulkan1.1','-Os',str(source),'-o',str(spv)]",
            )
        )


def prepare():
    tools()
    run(
        sys.executable, S / "build-adreno-metal-bridge.py", "--manifest-only", "--target", "macos27"
    )


def mesa():
    import runpy

    sys.path.insert(0, str(S))
    rt = runpy.run_path(str(S / "build-boot-runtime.py"))
    pins = json.loads((S / "data/adreno-compiler-inputs.json").read_text())
    src = X / ".cache/mesa-work"
    created = rt["checkout"](src, pins["mesa"])
    if read("git", "-C", src, "rev-parse", "HEAD^{tree}") != pins["mesa"]["tree"]:
        raise ValueError("Mesa source mismatch")
    if created:
        for p in pins["patches"]:
            run("git", "-C", src, "apply", X / p)
    rt["validate_recorded_patches"](X, src, pins)
    venv = X / ".cache/mesa-venv"
    if not (venv / "bin/meson").exists():
        run(sys.executable, "-m", "venv", venv)
        run(
            venv / "bin/python",
            "-m",
            "pip",
            "install",
            "--disable-pip-version-check",
            "-r",
            S / "requirements-adreno-compiler.txt",
        )
    run(venv / "bin/python", S / "build-turnip-darwin.py", "--target", "macos27")


def toolchain():
    os.environ.update(RUSTUP_HOME=str(X / "rustup"), RUSTUP_TOOLCHAIN="1.98.0")
    if not (
        X / "rustup/toolchains/1.98.0-aarch64-apple-darwin/lib/rustlib/aarch64-unknown-linux-gnu"
    ).is_dir():
        run(
            "rustup",
            "toolchain",
            "install",
            "1.98.0",
            "--profile",
            "minimal",
            "--target",
            "aarch64-unknown-linux-gnu",
            "--component",
            "rust-src",
            "--no-self-update",
        )


def archive():
    env = {
        **os.environ,
        "CARGO_TARGET_ARM64E_APPLE_DARWIN_RUSTFLAGS": "-C llvm-args=-enable-machine-outliner=never",
    }
    run(sys.executable, S / "build-adreno-metal-bridge.py", "--target", "macos27", env=env)


def plugin():
    run(
        sys.executable,
        S / "build-adreno-metal-plugin.py",
        "--target",
        "macos27",
        "--no-replay",
        "--reuse-bridge",
    )
    p = X / "build/adreno-metal-plugin-macos27/NativeAdrenoMetal.bundle"
    run("codesign", "--verify", "--strict", p)
    for name in ["NativeAdrenoMetal", "libvulkan_freedreno.dylib"]:
        f = p / "Contents/MacOS" / name
        if read("lipo", "-archs", f) != "arm64e":
            raise ValueError(name)
        run("codesign", "--verify", "--strict", f)


if __name__ == "__main__":
    os.umask(0o077)
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("target", choices=["prepare", "mesa", "bridge", "plugin", "macos"])
    action = parser.parse_args().target
    prepare()
    if action in ["mesa", "macos"]:
        mesa()
    if action in ["bridge", "macos"]:
        toolchain()
        archive()
    if action in ["plugin", "macos"]:
        plugin()
