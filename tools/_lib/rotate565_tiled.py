"""Build and host-verify the A690 LDS-tiled, LUT-free RGhA/BGRA -> RGB565 rotation shader.

Isolated output under .build/native/rotate565_{tiled,bgra}/ (never touches shared kernel/plugin builds).
"""
import hashlib
from pathlib import Path
import subprocess
import nm_air_a690 as air

OUT = air.ROOT / ".build/native/rotate565_tiled"
LL_SRC = air.ROOT / "gpu/display/GaokunRotate565Tiled.ll"
HOST_TEST = air.ROOT / "tests/rotate565_tiled_host.cpp"
HALF_HDR_DIR = air.upstream_repo("GopFramebuffer-latest")


def bgra_specialization(src):
    """Share the qualified LDS kernel, changing only load width and RGB packing."""
    if src.count("  %sx2 = shl i32 %sx, 1") != 1 or src.count(", %sx2\n") != 2:
        raise ValueError("review tiled shader source addressing")
    src = "; BGRA8 to RGB565 (specialized from GaokunRotate565Tiled.ll)\n" + src[src.index("target datalayout"):]
    src = src.replace("gaokun_rotate_half_565_tiled", "gaokun_rotate_bgra_565_tiled")
    src = src.replace("  %sx2 = shl i32 %sx, 1\n", "").replace(", %sx2\n", ", %sx\n")
    for i in range(2):
        a = src.index(f"  %si{i}_1 = add i64")
        b = src.index(f"  %px{i} = trunc i32", a)
        src = src[:a] + f"""  %r{i}p = lshr i32 %lo{i}, 8
  %r{i}m = and i32 %r{i}p, 63488
  %g{i}p = lshr i32 %lo{i}, 5
  %g{i}m = and i32 %g{i}p, 2016
  %b{i}p = lshr i32 %lo{i}, 3
  %b{i}m = and i32 %b{i}p, 31
  %rg{i} = or i32 %r{i}m, %g{i}m
  %rgb{i} = or i32 %rg{i}, %b{i}m
""" + src[b:]
    return src


def check_slices(source):
    """Execute the same AIR on the host, with all lanes meeting at one barrier."""
    begin = source.index("define void")
    barrier = source.index("  call void @air.wg.barrier")
    store = source.index("  ; Linear thread id", barrier)
    prep = source[begin:source.index("  ; ---- Pixel 0")]
    first = source[begin:barrier] + "  ret void\n}\n"
    second = prep + source[store:source.index("!llvm.module.flags")]
    name = "gaokun_rotate_bgra_565_tiled"
    return source[:begin] + first.replace(name, "gk_stage") + second.replace(name, "gk_store")


def check_bgra(out):
    source = bgra_specialization(LL_SRC.read_text())
    bgra_test = HOST_TEST.with_name("rotate565_bgra_host.cpp")
    if bgra_test.is_file():
        phases = out / "host-slices.ll"
        phases.write_text(check_slices(source))
        exe = out / "rotate565-bgra-diff"
        subprocess.run(["xcrun", "clang++", "-std=c++17", "-O2", "-Wno-override-module",
                        "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                        phases, bgra_test, "-o", exe], check=True)
        subprocess.run([exe], check=True)
    return source


def build(bgra=False):
    out = OUT.with_name("rotate565_bgra") if bgra else OUT
    out.mkdir(parents=True, exist_ok=True)
    src = LL_SRC
    if bgra:
        src = out / "bgra.ll"
        src.write_text(check_bgra(out))
    bitcode = subprocess.check_output(["/opt/homebrew/opt/llvm/bin/llvm-as", src, "-o", "-"])
    (out / "GaokunRotate565TiledAir.inc").write_text(
        "alignas(16) static const unsigned char gkRotate565TiledAir[]={"
        + ",".join(map(str, bitcode))
        + "};\n"
    )

    # Reuse direct-constants libair_to_nir.a if already built, else build in isolated out.
    lib = air.ROOT / ".build/native/rotate565/libair_to_nir.a"
    if not lib.is_file():
        lib = out / "libair_to_nir.a"
        if not lib.is_file():
            air.build(OUT, direct_constants=True)

    if not HOST_TEST.is_file():
        raise FileNotFoundError(f"missing AIR->IR3 exporter host harness: {HOST_TEST}")
    flags, link = air.a690_compiler_flags()
    exe = out / "rotate565-tiled-host"
    subprocess.run(
        [
            *flags,
            "-UNDEBUG",
            "-I", air.AIR / "include",
            "-I", air.ROOT / "gpu",
            "-I", HALF_HDR_DIR,
            "-I", out,
            *(["-DGK3_BGRA"] if bgra else []),
            HOST_TEST,
            lib,
            *link,
            "-o", exe,
        ],
        check=True,
    )
    inc = out / ("GaokunPackedBgraIR3.inc" if bgra else "GaokunPackedTiledIR3.inc")
    subprocess.run([exe, inc], check=True, env=air.compiler_env())
    if bgra:
        inc.write_text(inc.read_text().replace("packedTiled", "packedBgra"))
    print(hashlib.sha256(inc.read_bytes()).hexdigest(), inc)


if __name__ == "__main__":
    import argparse
    parser = argparse.ArgumentParser()
    parser.add_argument("--bgra", action="store_true")
    build(parser.parse_args().bgra)
