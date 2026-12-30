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
from paths import firmware_root
FW = firmware_root()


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
    require(g["interrupts"] == [0, 300, 4] and m["interrupt-names"] == ["hfi", "gmu"]
            and m["interrupts"] == [0, 304, 4, 0, 305, 4]
            and mmu["interrupts"][:12] == [0,672,4,0,673,4,0,680,4,0,681,4],
            "unexpected GPU interrupt map")
    require(g["reg"][:4] == [0, 0x3D00000, 0, 0x40000], "A690 core")
    require(mmu["dma_coherent"] and mmu["reg"] == [0, 0x3DA0000, 0, 0x20000], "SMMU")
    require(
        g["iommus"] == [ph, 0, 3072, ph, 1, 3072] and m["iommus"] == [ph, 5, 3072],
        "SIDs",
    )
    require(
        m["reg"]
        == [0, 0x3D6A000, 0, 0x34000, 0, 0x3DE0000, 0, 65536, 0, 0xB290000, 0, 65536],
        "GMU windows",
    )
    require(
        j["soc@0/clock-controller@3d90000"]["reg"] == [0, 0x3D90000, 0, 0x9000], "GPUCC"
    )
    require(
        j["reserved-memory/gpu-mem@8bf00000"]["reg"] == [0, 0x8BF00000, 0, 8192], "ZAP"
    )
    require(
        rsc["reg-names"] == ["drv-0", "drv-1", "drv-2"]
        and rsc["reg"][-4:] == [0, 0x18220000, 0, 0x10000]
        and rsc["qcom,tcs-offset"] == [0xD00]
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
        "SN0":0x50010, "SN4":0x5001c,"CE0":0x50054,
        "SH0": 0x50004,
        "MC0": 0x50000,
        "ACV": 0x500AC,
        "CN0": 0x5003C,
    }
    require({k: v["address"] for k, v in db.items()} == expect, "cmd-db")
    out = [
        "// Generated from Gaokun3 p12 DT and cmd-db. No other board.",
        "namespace gaokun {",
    ]

    def array(kind, name, vals):
        out.append(
            "static constexpr "
            + kind
            + " "
            + name
            + "[] = {"
            + ",".join(map(str, vals))
            + "};"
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
            out.append(
                f"static constexpr unsigned {levels}Count={count}, {levels}Address={addr};"
            )
        else:
            out.append(f"static constexpr uint32_t {name}=0x{addr:x};")
            raw = bytes.fromhex(db[name]["aux_hex"])
            require(
                len(raw) == 8
                and raw[6] == {"MC0": 0, "SH0": 1, "SN0":3, "SN4":3, "CE0":6,"CN0": 5, "ACV": 15}[name],
                name + " domain",
            )
            levels = "aux_" + name
            array("uint8_t", levels, raw)
        fields.append(f'{{"{name}",{addr},{levels},sizeof({levels}),{count}}}')
    out.append(
        "static constexpr struct {const char*name; uint32_t address;const uint8_t*aux;unsigned size,count;} resources[]={"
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


def gx_profile(target):
    """Use the pinned A690 tables, never another chip's clock or protection data."""
    import re

    base = CLOCK.parent.parent
    src = base / "src/adreno_a6xx.c"
    require(
        hashlib.sha256(src.read_bytes()).hexdigest()
        == "ab75fe567eb4c6a4396cccc716efc13d022964bd8572ca097002814926adaaad",
        "A690 reference changed",
    )
    data = src.read_text()
    layout = json.loads((R / "board/a690-msm.json").read_text())
    require(
        layout["chip_id"] & 0xFFFFFFFF == 0x06090000
        and layout["gmem_bytes"] == 4194304
        and layout["gmem_base"] == 0
        and layout["highest_bank_bit"] == 16
        and layout["ubwc_swizzle"] == 6
        and layout["macrotile_mode"] == 1
        and layout["uche_trap_base"] == 0x1FFFFFFFFF000,
        "p12 MSM layout mismatch",
    )
    out = [
        "// Apache-2.0. SC8280XP arrays from EwokOS adreno_a6xx.c, adapted to XNU.",
        "namespace gaokun::gx {",
        f"constexpr unsigned bank = {layout['highest_bank_bit']} - 13;",
        f"constexpr uint32_t macroTile = {layout['macrotile_mode']};",
        f"constexpr uint64_t trap = {layout['uche_trap_base']}ULL;",
    ]
    # Restrict generated definitions to names actually referenced. A few
    # autogenerated array names appear multiple times under different variants.
    tables = []
    for table, check in [
        (
            "a690_hwcg",
            "af43358dde9acf09f47bdafa6b1e1812763e68049dad98c8ee2ea6d0fe694383",
        ),
        (
            "a690_protect",
            "10aea10b5ed53e416da9215ef623d47df1bd1c0f20fef721611ebddf437aa60b",
        ),
    ]:
        body = data.split(" " + table + "[] = {", 1)[1].split("};", 1)[0]
        tokens = re.findall(r"REG_A6XX_\w+|A6XX_PROTECT_\w+|0x[0-9a-fA-F]+", body)
        require(
            hashlib.sha256(" ".join(tokens).lower().encode()).hexdigest() == check,
            "Gaokun3 Linux 63f4921 adreno catalog mismatch: " + table,
        )
        tables.append(body)
    text = (GPU / "GaokunGx.cpp").read_text() + tables[0]
    hdr = "\n".join(
        (base / "include/adreno" / f).read_text()
        for f in ("a6xx_regs.h", "a6xx_gmu_regs.h")
    )
    for name in sorted(set(re.findall(r"REG_A6XX_\w+", text))):
        hits = re.findall(
            r"^#define\s+" + name + r"\s+(0x[0-9a-fA-F]+)", hdr, re.MULTILINE
        )
        require(len(set(hits)) == 1, "ambiguous register " + name)
        out.append(f"constexpr uint32_t {name} = {hits[0]};")
    out.extend(
        [
            "struct Pair { uint32_t reg, val; };",
            "constexpr Pair hwcg[] = {",
            tables[0].split("{0, 0}")[0],
            "};",
            "constexpr uint32_t protect[] = {",
            tables[1]
            .replace("A6XX_PROTECT_RDONLY(", "span(false, ")
            .replace("A6XX_PROTECT_NORDWR(", "span(true, "),
            "};",
            "}",
        ]
    )
    target.write_text("\n".join(out) + "\n")


def port(t):
    gx_profile(t / "Gx.inc")
    profile(t / "Profile.inc")
    # QcomRpmhResource decodes an ARC list and stops at a zero. BCM payloads
    # carry binary units, widths and VCDs, so compare the full raw span.
    db = PIPA / "GpuPowerBoard.h"
    require(hashlib.sha256(db.read_bytes()).hexdigest() ==
            "3b245995f63ae13f9435b64c0a7374e5bd196e0c99ba3b826adc8605c89e3087", "Pipa cmd-db helper drift")
    code = db.read_text()
    (t / "RawDb.inc").write_text("// BSD-2-Clause-Patent, UniXNU-pipa GpuPowerBoard.h\n" +
        code[code.index("#define GPB_CMD_DB_BASE"):code.index("static inline const char *gpb_state_text")])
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
        if ext == ".h":
            require("A690GmuPowerGx(" in txt, "A690GmuPowerGx not found in .h")
            txt = txt.replace(
                "A690GmuStatus A690GmuPowerGx(",
                "extern unsigned A690GmuEnableIfpc;\n"
                "extern unsigned A690GmuBootBwIndex;\n"
                "A690GmuStatus A690GmuOobGpuSet(A690GmuDevice *d, uint32_t *was_off, uint32_t *polls_out);\n"
                "A690GmuStatus A690GmuOobGpuClear(A690GmuDevice *d);\n"
                "A690GmuStatus A690GmuPowerGx(",
                1,
            )
        else:
            require(
                "GMU_PWR_COL_INTER_FRAME_CTRL = 0x50c0, GMU_RPMH_CTRL = 0x50e8," in txt,
                "GMU_PWR_COL_INTER_FRAME_CTRL anchor missing",
            )
            txt = txt.replace(
                "GMU_PWR_COL_INTER_FRAME_CTRL = 0x50c0, GMU_RPMH_CTRL = 0x50e8,",
                "GMU_PWR_COL_INTER_FRAME_CTRL = 0x50c0, GMU_PWR_COL_INTER_FRAME_HYST = 0x50c1, GMU_RPMH_CTRL = 0x50e8,",
                1,
            )
            require("1, 1, 1, 0x9c40400u};" in txt, "Phase 5 INTER_FRAME_CTRL anchor missing")
            txt = txt.replace(
                "1, 1, 1, 0x9c40400u};",
                "1, 1, 1, A690GmuEnableIfpc ? 0x9c40403u : 0x9c40400u};",
                1,
            )
            phase5_write = (
                "        for (unsigned i = 0; i < sizeof regs / sizeof regs[0]; ++i)\n"
                "            if (core_write(d, regs[i], values[i], r)) {status = A690GmuIoError; goto failed;}"
            )
            require(phase5_write in txt, "Phase 5 write loop anchor missing")
            txt = txt.replace(
                phase5_write,
                "        if (A690GmuEnableIfpc) {\n"
                "            if (core_write(d, GMU_PWR_COL_INTER_FRAME_HYST, 0x000a1680u, r)) {status = A690GmuIoError; goto failed;}\n"
                "        }\n"
                + phase5_write,
                1,
            )
            phase5_read = (
                "        for (unsigned i = 0; i < sizeof regs / sizeof regs[0]; ++i) {\n"
                "            if (core_read(d, regs[i], &value, r)) {status = A690GmuIoError; goto failed;}\n"
                "            if (value != values[i]) {status = A690GmuStateMismatch; goto failed;}\n"
                "        }"
            )
            require(phase5_read in txt, "Phase 5 readback loop anchor missing")
            txt = txt.replace(
                phase5_read,
                phase5_read
                + "\n        if (A690GmuEnableIfpc) {\n"
                "            if (core_read(d, GMU_PWR_COL_INTER_FRAME_HYST, &value, r)) {status = A690GmuIoError; goto failed;}\n"
                "            if (value != 0x000a1680u) {status = A690GmuStateMismatch; goto failed;}\n"
                "        }",
                1,
            )
            require("A690GmuStatus A690GmuPowerGx(" in txt, "A690GmuPowerGx not found in .c")
            require("const uint32_t vote[3] = {1, perf_index, 0u};" in txt,
                    "A690GmuPowerGx vote anchor missing in .c")
            txt = txt.replace(
                "const uint32_t vote[3] = {1, perf_index, 0u};",
                "const uint32_t vote[3] = {1, perf_index, A690GmuBootBwIndex};",
                1,
            )
            txt = txt.replace(
                "A690GmuStatus A690GmuPowerGx(",
                "unsigned A690GmuEnableIfpc = 0;\n"
                "unsigned A690GmuBootBwIndex = 0;\n"
                "#define OOB_GPU_CLEAR_REQUEST 31\n"
                "A690GmuStatus A690GmuOobGpuSet(A690GmuDevice *d, uint32_t *was_off, uint32_t *polls_out) {\n"
                "    if (was_off) *was_off = 0;\n"
                "    if (polls_out) *polls_out = 0;\n"
                "    if (!d) return A690GmuArgument;\n"
                "    if (d->poisoned) return A690GmuPoisoned;\n"
                "    if (!d->startup.completed) return A690GmuStateMismatch;\n"
                "    A690GmuResult io = {0};\n"
                "    uint32_t st = 0, info = 0;\n"
                "    if (core_read(d, GMU_SPTPRAC_PWR_CLK_STATUS, &st, &io)) return A690GmuIoError;\n"
                "    if (was_off) *was_off = (st & GX_OFF_BITS) ? 1u : 0u;\n"
                "    if (core_read(d, GMU_GMU2HOST_INTR_INFO, &info, &io)) return A690GmuIoError;\n"
                "    if (info & CM3_FATAL) return A690GmuFault;\n"
                "    if (info & (1u << OOB_GPU_SET_ACK)) return A690GmuStateMismatch;\n"
                "    uint64_t start = 0, now = 0;\n"
                "    if (d->services.now_us(d->services.cookie, &start)) return A690GmuClockError;\n"
                "    if (core_write(d, GMU_HOST2GMU_INTR_SET, 1u << OOB_GPU_SET_REQUEST, &io) || d->io.barrier(d->io.cookie)) return A690GmuIoError;\n"
                "    A690GmuStatus status = A690GmuTimeout;\n"
                "    for (unsigned p = 1; p <= 2000; ++p) {\n"
                "        if (core_read(d, GMU_GMU2HOST_INTR_INFO, &info, &io)) return A690GmuIoError;\n"
                "        if (polls_out) *polls_out = p;\n"
                "        if (info & CM3_FATAL) return A690GmuFault;\n"
                "        if (info & (1u << OOB_GPU_SET_ACK)) { status = A690GmuSuccess; break; }\n"
                "        if (d->services.now_us(d->services.cookie, &now) || now < start) return A690GmuClockError;\n"
                "        if (now - start >= 10000) break;\n"
                "        if (d->services.wait_us(d->services.cookie, p <= 20 ? 5u : 50u)) return A690GmuClockError;\n"
                "    }\n"
                "    if (core_write(d, GMU_GMU2HOST_INTR_CLR, 1u << OOB_GPU_SET_ACK, &io) || d->io.barrier(d->io.cookie)) return A690GmuIoError;\n"
                "    if (status != A690GmuSuccess) return status;\n"
                "    if (core_read(d, GMU_SPTPRAC_PWR_CLK_STATUS, &st, &io)) return A690GmuIoError;\n"
                "    if (st & GX_OFF_BITS) return A690GmuStateMismatch;\n"
                "    return A690GmuSuccess;\n"
                "}\n"
                "A690GmuStatus A690GmuOobGpuClear(A690GmuDevice *d) {\n"
                "    if (!d) return A690GmuArgument;\n"
                "    if (d->poisoned) return A690GmuPoisoned;\n"
                "    if (!d->startup.completed) return A690GmuStateMismatch;\n"
                "    A690GmuResult io = {0};\n"
                "    uint32_t info = 0;\n"
                "    if (core_read(d, GMU_GMU2HOST_INTR_INFO, &info, &io)) return A690GmuIoError;\n"
                "    if (info & CM3_FATAL) return A690GmuFault;\n"
                "    if (core_write(d, GMU_HOST2GMU_INTR_SET, 1u << OOB_GPU_CLEAR_REQUEST, &io) || d->io.barrier(d->io.cookie)) return A690GmuIoError;\n"
                "    return A690GmuSuccess;\n"
                "}\n"
                "A690GmuStatus A690GmuPowerGx(",
                1,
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
    text = text[text.index("/* clk-rcg2.c register layout") :].replace(
        "\nstatic ", "\n"
    )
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
            for name in (
                "AdrenoFirmware",
                "AdrenoHfi",
                "AdrenoHfiStartup",
                "AdrenoHfiVotes",
            )
        ]
        files += [
            MMU / ("ArmSmmu4K" + suffix + ".c")
            for suffix in ("", "Context", "Program", "Streams", "Audit", "TableMemory")
        ]
        files += [
            QCOM / "QcomMdt.c",
            QCOM / "QcomRpmh.c",
            SRC / "Adreno740/NativeAdrenoSha256.cpp",
            t / "A690Gmu.c",
            GPU / "GaokunPlan.cpp",
            GPU / "GaokunStart.cpp",
            GPU / "GaokunRsc.cpp",
            GPU / "GaokunIrq.cpp",
            GPU / "GaokunZap.cpp",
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
        run_host = not compile_only and (R / "tests/platform.cpp").is_file()
        for native in [True, False] if run_host else [True]:
            objs = []
            for f in files + (
                [MMU / "ArmSmmu4KMmio.c", GPU / "GaokunKit.cpp"] if native else []
            ):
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
                run(
                    "/opt/homebrew/opt/llvm/bin/llvm-ar",
                    "--format=darwin",
                    "rcsD",
                    ar,
                    *objs,
                )
                require(
                    read("lipo", "-archs", ar) == "arm64e",
                    "wrong platform architecture",
                )
            else:
                run(
                    "xcrun",
                    "clang++",
                    "-std=c++23",
                    *common,
                    *san,
                    *objs,
                    R / "tests/platform.cpp",
                    R / "tests/rsc.cpp",
                    R / "tests/zap.cpp",
                    R / "tests/irq.cpp",
                    "-o",
                    t / "test",
                )
                run(t / "test", FW)
        sdk_out = dest / "platform-headers"
        sdk_out.mkdir(exist_ok=True)
        for f in [
            GPU / "GaokunA690.h",
            GPU / "GaokunGmuBw.h",
            GPU / "GaokunKit.h",
            GPU / "GaokunRsc.h",
            GPU / "GaokunIrq.h",
            GPU / "GaokunResources.h",
            GPU / "GaokunZap.h",
            t / "A690Gmu.h",
            QCOM / "QcomRpmh.h",
            QCOM / "QcomMdt.h",
            *KIT.glob("*.h"),
            *MMU.glob("*.h"),
        ]:
            shutil.copyfile(f, sdk_out / f.name)
        ar.replace(dest / ar.name)
        print(
            "PASS arm64e A690 platform library. No live mappings or firmware execution."
        )


if __name__ == "__main__":
    import argparse

    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument(
        "--compile-only",
        action="store_true",
        help="Build without private firmware or hardware simulation",
    )
    build(ap.parse_args().compile_only)
