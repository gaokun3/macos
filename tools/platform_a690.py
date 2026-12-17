"""Compile the non-autostart A690 bring-up object library and run isolated host tests."""

import hashlib
import json
import os
import shutil
import tempfile
from pathlib import Path

from stack import R, X, read, run

GPU = R / "gpu/native"
SRC = X / "src"
KIT = X / "kits/AdrenoFirmware"
MMU = X / "kits/ArmSmmu4K"
QCOM = SRC / "Gaokun3-UniXNU/UniXNU-gaokun3/drivers/GaokunR3Support/qcom"
PIPA = SRC / "UniXNU-pipa/package"
CLOCK = SRC / "ewokos.hardwares/qcom/8gen3/system/libs/adreno/src/adreno_gpucc.c"
FW = R / ".local/firmware"


def require(flag, why):
    if not flag:
        raise ValueError(why)


def profile(target):
    b = json.loads((R / "board/gaokun3.json").read_text())
    j = json.loads((R / "board/a690-live.json").read_text())
    g = j["soc@0/gpu@3d00000"]
    m = j["soc@0/gmu@3d6a000"]
    mmu = j["soc@0/iommu@3da0000"]
    rsc = j["soc@0/rsc@18200000"]
    ph = mmu["phandle"][0]
    require(mmu["dma_coherent"] and mmu["reg"] == [0, 0x3DA0000, 0, 0x20000], "SMMU")
    require(g["iommus"] == [ph, 0, 3072, ph, 1, 3072] and m["iommus"] == [ph, 5, 3072], "SIDs")
    require(
        m["reg"] == [0, 0x3D6A000, 0, 0x34000, 0, 0x3DE0000, 0, 65536, 0, 0xB290000, 0, 65536],
        "GMU windows",
    )
    require(j["soc@0/clock-controller@3d90000"]["reg"] == [0, 0x3D90000, 0, 0x9000], "GPUCC")
    require(j["reserved-memory/gpu-mem@8bf00000"]["reg"] == [0, 0x8BF00000, 0, 8192], "ZAP")
    require(
        rsc["qcom,tcs-offset"] == [0xD00]
        and rsc["qcom,drv-id"] == [2]
        and rsc["qcom,tcs-config"][:2] == [2, 2],
        "RSC",
    )
    require(
        j["freq_hz"]
        == [x * 1000000 for x in b["gpu"]["linux_frequency_mhz"]]
        == [p[0] for p in g["opp"]],
        "GPU clocks",
    )
    require(
        len(g["opp"]) == 8
        and g["opp"][0][:3] == [270000000, 64, 1804000]
        and [q[:2] for q in m["opp"]] == [[200000000, 48], [500000000, 128]],
        "OPP",
    )
    db = j["cmd_db"]
    expect = {
        "gfx.lvl": 0x30050,
        "mx.lvl": 0x30010,
        "cx.lvl": 0x30000,
        "SH0": 0x50004,
        "MC0": 0x50000,
        "ACV": 0x500AC,
        "CN0": 0x5003C,
    }
    require({k: v["address"] for k, v in db.items()} == expect, "cmd-db")
    out = ["// Generated from Gaokun3 p12 DT and cmd-db. No other board.", "namespace gaokun {"]

    def array(kind, name, vals):
        out.append(
            "static constexpr " + kind + " " + name + "[] = {" + ",".join(map(str, vals)) + "};"
        )

    for name, node in [("gpu", g), ("gmu", m)]:
        array("uint64_t", name + "_hz", [0] + [p[0] for p in node["opp"]])
        array("uint32_t", name + "_level", [0] + [p[1] for p in node["opp"]])
    array("uint32_t", "gpu_peak", [0] + [p[2] for p in g["opp"]])
    fields = []
    for name, addr in expect.items():
        levels = "nullptr"
        count = 0
        if name.endswith(".lvl"):
            levels = name.split(".")[0]
            aux = bytes.fromhex(db[name]["aux_hex"])
            require(len(aux) == 32 and aux[:2] == b"\0\0", "rail format")
            count = next((i for i in range(1, 16) if not any(aux[2 * i :])), 16)
            array("uint8_t", levels, aux)
        else:
            out.append(f"static constexpr uint32_t {name}=0x{addr:x};")
            raw = bytes.fromhex(db[name]["aux_hex"])
            require(
                len(raw) == 8 and raw[6] == {"MC0": 0, "SH0": 1, "CN0": 5, "ACV": 15}[name],
                name + " domain",
            )
            if name in ("MC0", "SH0"):
                array("uint8_t", "aux_" + name, raw)
        fields.append(f'{{"{name}",{addr},{levels},{count}}}')
    out.append(
        "static constexpr struct {const char*name; uint32_t address;const uint8_t*levels;unsigned count;} resources[]={"
        + ",".join(fields)
        + "};"
    )
    for key, file in [
        ("gmu", "a660_gmu.bin"),
        ("sqe", "a660_sqe.fw"),
        ("zap", "qcdxkmsuc8280.mbn"),
    ]:
        array("uint8_t", "hash_" + key, bytes.fromhex(b["firmware_sha256"][file]))
    out.append("}")
    target.write_text("\n".join(out) + "\n")


def port(t):
    profile(t / "Profile.inc")
    for ext in (".c", ".h"):
        shutil.copyfile(PIPA / ("A650Gmu" + ext), t / ("A650Gmu" + ext))
    run("git", "apply", "--no-index", GPU / "gmu-690.patch", cwd=t)
    for ext in (".c", ".h"):
        txt = (
            (t / ("A650Gmu" + ext))
            .read_text()
            .replace("A650", "A690")
            .replace("PIPA_A690", "GAOKUN_A690")
        )
        (t / ("A690Gmu" + ext)).write_text(
            "/* Gaokun3 SC8280XP port of xVanTuring/UniXNU-pipa. */\n" + txt
        )
    text = CLOCK.read_text()
    require(
        hashlib.sha256(CLOCK.read_bytes()).hexdigest()
        == "9681a10ce190fc7fc14893847926791ccac12ad1d43f07762b7cbeb9abafbf5d",
        "GPUCC reference changed",
    )
    text = text[text.index("/* clk-rcg2.c register layout") :].replace("\nstatic ", "\n")
    (t / "Clock.inc").write_text(
        "/* Apache-2.0. EwokOS SC8280XP, adapted to per-device operations. */\n" + text
    )


def build(compile_only=False):
    os.umask(0o077)
    sdk = Path(read("xcrun", "--sdk", "macosx", "--show-sdk-path"))
    dest = X / "build/arm64e"
    dest.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=X) as tmp:
        t = Path(tmp)
        port(t)
        files = [
            KIT / (name + ".c")
            for name in ("AdrenoFirmware", "AdrenoHfi", "AdrenoHfiStartup", "AdrenoHfiVotes")
        ]
        files += [
            MMU / ("ArmSmmu4K" + suffix + ".c") for suffix in ("", "Context", "Program", "Streams")
        ]
        files += [
            QCOM / "QcomMdt.c",
            QCOM / "QcomRpmh.c",
            SRC / "Adreno740/NativeAdrenoSha256.cpp",
            t / "A690Gmu.c",
            GPU / "GaokunPlan.cpp",
            GPU / "GaokunStart.cpp",
        ]
        common = [
            "-Wall",
            "-Wextra",
            "-Werror",
            "-Wno-unused-parameter",
            "-O2",
            *["-I" + str(i) for i in [t, GPU, KIT, MMU, QCOM, SRC / "Adreno740"]],
        ]
        san = ["-fsanitize=address,undefined", "-fno-sanitize-recover=all"]
        kernel = [
            "-target",
            "arm64e-apple-macos27.0",
            "-ffreestanding",
            "-mgeneral-regs-only",
            "-fstack-protector-strong",
            "-DKERNEL",
            "-DKERNEL_EXTENSION",
            "-isysroot",
            sdk,
            "-isystem",
            sdk / "System/Library/Frameworks/Kernel.framework/Headers",
            "-Wframe-larger-than=4096",
        ]
        for native in [True] if compile_only else [True, False]:
            objs = []
            for f in files + ([MMU / "ArmSmmu4KMmio.c", GPU / "GaokunKit.cpp"] if native else []):
                opts = (
                    ["-std=c++23", "-fno-rtti", "-fno-exceptions"]
                    if f.suffix == ".cpp"
                    else ["-std=c11"]
                )
                obj = t / (f.stem + (".arm64e.o" if native else ".o"))
                run(
                    "xcrun",
                    "clang",
                    *common,
                    *opts,
                    *(kernel if native else san),
                    "-c",
                    f,
                    "-o",
                    obj,
                )
                objs.append(obj)
            if native:
                ar = t / "libGaokunA690Platform.a"
                run("/opt/homebrew/opt/llvm/bin/llvm-ar", "--format=darwin", "rcsD", ar, *objs)
                require(read("lipo", "-archs", ar) == "arm64e", "wrong platform architecture")
            else:
                run(
                    "xcrun",
                    "clang++",
                    "-std=c++23",
                    *common,
                    *san,
                    *objs,
                    R / "tests/platform.cpp",
                    "-o",
                    t / "test",
                )
                run(t / "test", FW)
        sdk_out = dest / "platform-headers"
        sdk_out.mkdir(exist_ok=True)
        for f in [
            GPU / "GaokunA690.h",
            GPU / "GaokunKit.h",
            t / "A690Gmu.h",
            QCOM / "QcomRpmh.h",
            QCOM / "QcomMdt.h",
            *KIT.glob("*.h"),
            *MMU.glob("*.h"),
        ]:
            shutil.copyfile(f, sdk_out / f.name)
        ar.replace(dest / ar.name)
        print("PASS arm64e A690 platform library. No live mappings or firmware execution.")


if __name__ == "__main__":
    import argparse

    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument(
        "--compile-only",
        action="store_true",
        help="Build without private firmware or hardware simulation",
    )
    build(ap.parse_args().compile_only)
