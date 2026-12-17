"""Build native AIR and a 27.0 arm64e encoder. Do not change plugin, trust or p5."""

import json
import shutil
from pathlib import Path

from d30 import R, digest, require
from stack import X, read, run


def build():
    dest = X / "native/rotate"
    dest.mkdir(parents=True, exist_ok=True)
    pin = json.loads((R / "sources.json").read_text())
    root = X / "src/AdrenoMetal"
    gop = X / "src/GopFramebuffer"
    for project in (root, gop):
        require(
            read("git", "-C", project, "rev-parse", "HEAD")
            == pin["UniXNU/" + project.name]
            and not read("git", "-C", project, "status", "--porcelain", "-uno"),
            "unverified source",
        )
    src = (root / "shaders/scanout_convert.ll").read_text()
    # Use the upstream integer/LUT kernels that the Metal bridge accepts.
    # Physical output threads write adjacent words. Inverse clockwise rotation
    # samples (dstY*scale,(1599-dstX)*scale) in the landscape source.
    old = "  %srow = mul i64 %y64, %ss64"
    require(
        src.count(old) == 2 and src.count("  %iny = icmp ult i32 %y, %h") == 2,
        "AIR source changed",
    )
    src = src.replace("@scanout_convert", "@gaokun_rotate_half").replace(
        "@scanout_opaque", "@gaokun_rotate_bgra"
    )
    src = src.replace(
        "; p: width, height, source row pitch in words, destination row pitch in words.",
        "; p: output width, scale, scaled source pitch and destination pitch in words.",
    )
    src = src.replace("  %iny = icmp ult i32 %y, %h", "  %iny = icmp ult i32 %y, 2560")
    src = src.replace(
        old,
        """  %scale64 = zext i32 %h to i64
  %sx = mul i64 %y64, %scale64
  %sy = sub i64 1599, %x64
  %srow = mul i64 %sy, %ss64""",
    )
    src = src.replace("%x2 = shl i64 %x64, 1", "%x2 = shl i64 %sx, 1").replace(
        "%si = add i64 %srow, %x64", "%si = add i64 %srow, %sx"
    )
    require(
        src.count("%di = add i64 %drow, %x64") == 2
        and src.count("%srow, %sx") == 1
        and src.count("shl i64 %sx") == 1,
        "unexpected index",
    )
    ll = dest / "GaokunRotate.ll"
    ll.write_text(src)
    air = ll.with_suffix(".air")
    llvm = Path("/opt/homebrew/opt/llvm/bin")
    run(llvm / "llvm-as", ll, "-o", air)
    decoded = read(llvm / "llvm-dis", air, "-o", "-")
    require(
        'target triple = "air64_v28-apple-macosx26.0.0"' in decoded
        and all(
            "define void @gaokun_rotate_" + fn in decoded for fn in ("half", "bgra")
        )
        and "!air.kernel =" in decoded,
        "AIR roundtrip failed",
    )
    raw = air.read_bytes()
    (dest / "GaokunRotateAir.inc").write_text(
        "alignas(16) static const unsigned char gkRotateAir[]={"
        + ",".join(map(str, raw))
        + "};\n"
    )
    shutil.copyfile(root / "LICENSE", dest / "LICENSE-AdrenoMetal")
    obj = dest / "GaokunRotate.o"
    run(
        "xcrun",
        "clang++",
        "-target",
        "arm64e-apple-macos27.0",
        "-isysroot",
        read("xcrun", "--sdk", "macosx", "--show-sdk-path"),
        "-std=c++17",
        "-fobjc-arc",
        "-fblocks",
        "-O2",
        "-Wall",
        "-Wextra",
        "-Werror",
        "-I",
        gop,
        "-I",
        dest,
        "-c",
        R / "gpu/display/GaokunRotate.mm",
        "-o",
        obj,
    )
    print(air, digest(air), obj, digest(obj))


if __name__ == "__main__":
    build()
