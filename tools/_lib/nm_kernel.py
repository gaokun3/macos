"""Stage the existing NM14 backend and packed/UBWC4 rotation shaders for XNU."""

import hashlib
from pathlib import Path
import re
import subprocess


def build_rotate565():
    """Generate the packed RGB565 sister of the pinned A690 rotation shader."""
    import nm_air_a690 as air

    out = air.ROOT / ".build/native/rotate565"
    out.mkdir(parents=True, exist_ok=True)
    directory, digest = ROTATE_INPUTS["GaokunRotate.ll"]
    source = (air.ROOT / directory / "GaokunRotate.ll").read_bytes()
    if hashlib.sha256(source).hexdigest() != digest:
        raise ValueError("unreviewed rotation AIR")
    text = source.decode()
    start = text.index("  %sy =")
    end = text.index("  %ds64 =", start)
    pixel = text[start:text.index("  %rs =", start)] + """  %r5 = lshr i32 %rv, 3
  %g6 = lshr i32 %gv, 2
  %b5 = lshr i32 %bv, 3
  %rs = shl i32 %r5, 11
  %gs = shl i32 %g6, 5
  %rg = or i32 %rs, %gs
  %rgb = or i32 %rg, %b5
"""

    def lane(n):
        code = pixel.replace("1599, %x64", f"{1599-n}, %column")
        return re.sub(
            r"%([a-z][a-z0-9]*)\b",
            lambda m: m[0] if m[1] in ("column", "ss64", "sx", "src", "table") else m[0] + f"_{n}",
            code,
        )

    text = (
        text[:start]
        + "  %column = shl i64 %x64, 1\n"
        + lane(0)
        + lane(1)
        + "  %high = shl i32 %rgb_1, 16\n  %px = or i32 %rgb_0, %high\n"
        + text[end:]
    )
    ll = out / "Packed.ll"
    ll.write_text(text)
    bitcode = subprocess.check_output(["/opt/homebrew/opt/llvm/bin/llvm-as", ll, "-o", "-"])
    (out / "GaokunRotateAir.inc").write_text(
        "alignas(16) static const unsigned char gkRotateAir[]={"
        + ",".join(map(str, bitcode))
        + "};\n"
    )
    flags, link = air.a690_compiler_flags()
    exe = out / "export"
    lib = out / "libair_to_nir.a"
    if not lib.is_file():
        air.build(out, direct_constants=True)
        lib = out / "libair_to_nir.a"
    host_src = air.ROOT / "tests/nm_air_rotate_host.cpp"
    if not host_src.is_file():
        raise FileNotFoundError(f"missing AIR->IR3 exporter host harness: {host_src}")
    subprocess.run(
        [*flags, "-UNDEBUG", "-DGK_PACKED=1", "-I", air.AIR / "include", "-I", air.ROOT / "gpu",
         "-I", out, host_src, lib, *link, "-o", exe],
        check=True,
    )
    inc = out / "GaokunPackedIR3.inc"
    subprocess.run([exe, inc], check=True, env=air.compiler_env())
    print(hashlib.sha256(inc.read_bytes()).hexdigest(), inc)


def build_ubwc4():
    """Compile the Gaokun3 A690 UBWC4 packer against the pinned Mesa build."""
    import nm_air_a690 as air

    out = air.ROOT / ".build/native/ubwc4"
    source = air.ROOT / "gpu/display/GaokunUbwc4Pack.ll"
    header = out / "GaokunUbwc4IR3.inc"
    out.mkdir(parents=True, exist_ok=True)
    bc = subprocess.check_output(["/opt/homebrew/opt/llvm/bin/llvm-as", source, "-o", "-"])
    (out / "GaokunUbwc4PackAir.inc").write_text(
        "alignas(16) static const unsigned char gkUbwc4PackAir[]={"
        + ",".join(map(str, bc))
        + "};\n"
    )
    lib = air.ROOT / ".build/native/rotate565/libair_to_nir.a"
    if not lib.is_file():
        lib = out / "libair_to_nir.a"
        if not lib.is_file():
            air.build(out, direct_constants=True)
    oracle = out / "ubwc-air.o"
    subprocess.run(
        ["xcrun", "clang", "-O2", "-Wno-override-module", "-c", source, "-o", oracle],
        check=True,
    )
    flags, link = air.a690_compiler_flags()
    for test in ("ubwc4_dpu8_rot_host", "ubwc4_pack_a690_host"):
        exe = out / test
        subprocess.run(
            [*flags, "-UNDEBUG", "-I", air.AIR / "include", "-I", air.ROOT / "gpu",
             "-I", air.ROOT / ".build/src/GopFramebuffer", "-I", out,
             air.ROOT / "tests" / (test + ".cpp"), oracle, lib, *link, "-o", exe],
            check=True,
        )
        args = [header.with_suffix(".tmp")] if test == "ubwc4_pack_a690_host" else []
        subprocess.run([exe, *args], check=True, env=air.compiler_env())
    header.with_suffix(".tmp").replace(header)
    print(hashlib.sha256(header.read_bytes()).hexdigest(), header)


def stage(source: Path, gen: Path):
    target = gen / "nm14"
    target.mkdir()
    files = {"GaokunA690" + family + "Pm4.h"
             for family in ("Graphics", "VaryingTexture", "TexturedQuad")}
    for src in source.glob("*.h"):
        text = src.read_text().replace('"../native/GaokunA690Pm4.h"', '"GaokunA690Pm4.h"')
        if src.name == "GaokunA690CanaryRunner.h":
            request = "struct A690CanaryRunnerRequest {"
            verified = "if(out->nm0!=A690CanaryNm0Code::Ok)return out->status;"
            if text.count(request) != 1 or text.count(verified) != 1:
                raise ValueError("unexpected NM14 compute boundary")
            text = text.replace(request, request + "\n    bool computeOnly=false;")
            text = text.replace(verified, verified + "\n    if(request.computeOnly) "
                                "return out->status=A690CanaryRunnerStatus::Ok;")
        if src.name in files:
            for axis in ("width", "height"):
                old = f"graphicsFloatBits(static_cast<float>(sub.{axis})/2.0f)"
                if text.count(old) != 2:
                    raise ValueError(f"unexpected NM14 viewport in {src.name}")
                text = text.replace(old, f"gkHalfExtent(sub.{axis})")
            old = ("const float sw=static_cast<float>(f.width)/2.0f,"
                   "sh=static_cast<float>(f.height)/2.0f;")
            if text.count(old) != 1 or any(text.count(f"gvFloatBits(s{a})") != 1 for a in "wh"):
                raise ValueError(f"unexpected NM14 viewport decoder in {src.name}")
            text = text.replace(old, "").replace("gvFloatBits(sw)", "gkHalfExtent(f.width)")
            text = text.replace("gvFloatBits(sh)", "gkHalfExtent(f.height)")
            files.remove(src.name)
        (target / src.name).write_text(text)
    if files:
        raise ValueError(f"missing NM14 sources {sorted(files)}")
    from paths import ROOT as root
    rotate = root / ".build/native/rotate"
    if not (rotate / "GaokunRotateIR3.inc").is_file():
        subprocess.run(["make", "local-nm-rotate"], cwd=root, check=True)
    if not (root / ".build/native/rotate565/GaokunPackedIR3.inc").is_file():
        build_rotate565()
    if not (root / ".build/native/rotate565_tiled/GaokunPackedTiledIR3.inc").is_file():
        from rotate565_tiled import build as build_tiled
        build_tiled()
    if not (root / ".build/native/rotate565_bgra/GaokunPackedBgraIR3.inc").is_file():
        from rotate565_tiled import build as build_tiled
        build_tiled(bgra=True)
    if not (root / ".build/native/ubwc4/GaokunUbwc4IR3.inc").is_file():
        build_ubwc4()
    for name, (src, expected) in ROTATE_INPUTS.items():
        data = (root / src / name).read_bytes()
        if hashlib.sha256(data).hexdigest() != expected:
            raise ValueError(f"unexpected {name}, rebuild and review make local-nm-rotate")
        if not name.endswith(".ll"):
            (target / name).write_bytes(data)


ROTATE_INPUTS = {
    "GaokunUbwc4Pack.ll": ("gpu/display", "045560be8a7ea72a82c63e0e8fffa931ca88ee3d8c70997738e4bcf0825e6ca4"),
    "GaokunUbwc4IR3.inc": (".build/native/ubwc4", "05e507f87847a61dae1f89b7867c1886835f08805c6144b3d24b2aa0f85e3b5d"),
    "GaokunPackedIR3.inc": (".build/native/rotate565", "319a8b7279ce5011e658675e5b661530e364da42c668bf2c09f1fa107913b702"),
    # Rebuilt in the standalone rework with the pinned Mesa 85fda3b3 + UniXNU 733ec93 patch set; the copied
    # parent hashes were produced from an older local Mesa patch baseline. Both host differential tests pass.
    "GaokunPackedBgraIR3.inc": (".build/native/rotate565_bgra", "4e704fc33a1bda15fe16326ee3e1e6cee00a2dbd5ca517b6686955bdee673785"),
    "GaokunPackedTiledIR3.inc": (".build/native/rotate565_tiled", "1eaf9fecf42fbe601bc4af3ffe8308106710e8c246157b8328d399d23456c87c"),
    "GaokunRotate.ll": (".build/native/rotate", "d867fb57138e23c4c49c3449c99b9fd75edb4bffe732f724dad0c803cc5e34c7"),
    "GaokunRotateIR3.inc": (".build/native/rotate", "ff9aff528107e502d55867326cdd6841793e8d7b232e091d5f5b73b1dc9b1982"),
    "NativeHalfCodes.h": (".build/src/GopFramebuffer", "a7271b437deb79b1c5e2fc59e6d06a70ba07edca7155ba408222de978c48dcef"),
}
