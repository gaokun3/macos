"""Build only the shared macOS ABI bindings and this board's private probe."""

import release_apfs as release_os
import json
import os
import shutil
import subprocess as sp
import sys
from pathlib import Path

import native
import platform_a690 as a690
from d30 import PROFILE, digest, require
from paths import firmware_file, kernel_src_pins
from stack import R, X, read, run

Z = R / "board/gaokun3"
SHENG = X / "src/UniXNU-sheng"


def kernel_cpp(tree, src, obj, extra):
    base = tree / "build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837"
    record = base / (
        "iokit/DEVELOPMENT/IOPlatformExpert.cpo.json"
        if src.suffix == ".cpp"
        else "osfmk/DEVELOPMENT/startup.o.json"
    )
    # As in gts8wifi's build-gop-legacy-display-27.py, sysctl_io_number
    # requires the target BSD headers and flags, not the osfmk startup TU.
    if src.name in ("GaokunBacklightSysctl.c", "GaokunTelemetrySysctl.c",
                    "GaokunRscSysctl.c", "GaokunLlccSysctl.c",
                    "GaokunAutoDrrSysctl.c", "GaokunFpSysctl.c"):
        record = base / "bsd/DEVELOPMENT/bsd_init.o.json"
    r = json.loads(record.read_text().strip().rstrip(","))
    args = iter(r["arguments"])
    result = []
    for a in args:
        if a in ("-MT", "-MF", "-MJ", "-o"):
            next(args)
        elif a == r["file"]:
            result.append(str(src))
        elif a == "-Xclang":
            val = next(args)
            if not val.startswith("-W"):
                result.extend((a, val))
        elif not a.startswith("-W"):
            result.append(a)
    require(
        str(src) in result and any("arm64e" in x for x in result),
        "missing native compiler target",
    )
    run(
        *result,
        "-o",
        obj,
        "-Wall",
        "-Wextra",
        "-Werror",
        "-Wno-incompatible-sysroot",
        "-Wno-unused-parameter",
        "-Wno-c99-designator",
        "-Wno-unnecessary-virtual-specifier",
        "-Wno-reorder-init-list",
        "-Wno-deprecated-enum-enum-conversion",
        "-I",
        tree / ".cache/xnu-work/osfmk",
        *extra,
        cwd=r["directory"],
    )


def entry(tree):
    out = tree / "build/gaokun3"
    out.mkdir(exist_ok=True, parents=True)
    selected = X / "gaokun3-va" if os.environ.get("GK3_USER_VA47") == "1" else Z
    physical = os.environ.get("GK3_DEVICE") == "1"
    wake = "-DGK3_DISPLAY_IRQ=" + str(
        int(physical and os.environ.get("GK3_BUILD_KIND") in ("display-irq", "stable"))
    )
    if physical:
        selected = X / "gaokun3-device"
    require(
        Path(os.environ["UNIXNU_DEVICE"]).resolve() == selected.resolve(), "wrong board"
    )
    # Architecture and platform tags from the actual XNU compile records.
    # Never mix macOS SDK user-mode objects with arm64e.kernel objects.
    import tempfile

    with tempfile.TemporaryDirectory(dir=out) as tmp:
        gen = Path(tmp)
        a690.port(gen)
        shutil.copyfile(gen / "A690Gmu.h", out / "A690Gmu.h")
        ring = gen / "Adreno690"
        native.patch(ring)
        for header in ("NativeAdrenoRing.h", "NativeAdrenoCpInit.h"):
            shutil.copyfile(ring / header, out / header)
        pm4 = X / "kits/AdrenoPM4"
        platform = [
            a690.KIT / (k + ".c")
            for k in (
                "AdrenoFirmware",
                "AdrenoHfi",
                "AdrenoHfiStartup",
                "AdrenoHfiVotes",
            )
        ]
        streams = gen / "ArmSmmu4KStreams.c"
        shutil.copyfile(a690.MMU / streams.name, streams)
        run("git", "apply", "--no-index", a690.GPU / "sc8280xp-streams.patch", cwd=gen)
        platform += [
            streams if k == "Streams" else a690.MMU / ("ArmSmmu4K" + k + ".c")
            for k in (
                "",
                "Context",
                "Program",
                "Streams",
                "Mmio",
                "Audit",
                "TableMemory",
            )
        ]
        platform += [
            a690.QCOM / "QcomMdt.c",
            a690.QCOM / "QcomRpmh.c",
            ring / "NativeAdrenoSha256.cpp",
            gen / "A690Gmu.c",
            a690.GPU / "GaokunPlan.cpp",
            a690.GPU / "GaokunStart.cpp",
            a690.GPU / "GaokunRsc.cpp",
            a690.GPU / "GaokunIrq.cpp",
            a690.GPU / "GaokunZap.cpp",
            a690.GPU / "GaokunKit.cpp",
        ]
        if physical:
            import desktop_gpu

            platform += [
                Z / "native/GaokunCold.cpp",
                a690.MMU / "ArmSmmu4KLive.c",
                *desktop_gpu.core(ring),
                a690.GPU / "GaokunDesktop.cpp",
            ]
        inc = [
            "-I" + str(p)
            for p in (gen, ring, pm4, a690.GPU, a690.KIT, a690.MMU, a690.QCOM)
        ]
        if physical and os.environ.get("GK3_BUILD_KIND") in ("stable", "usb-budget"):
            inc.append("-DGK3_WC_BUDGET=1")
            if os.environ.get("GK3_BUILD_KIND") == "stable":
                import nm_kernel
                nm_kernel.stage(a690.GPU.parent / "nativemetal", gen)
                inc.extend(("-DGK3_MAIN=1", "-DGK3_NM_KERNEL=1",
                            "-iquote", str(X / "src/UniXNU/drivers/GopFramebuffer")))
        for name, sources in [
            ("Platform", platform),
            (
                "Ring",
                [
                    pm4 / "AdrenoPM4.c",
                    ring / "NativeAdrenoRing.cpp",
                    ring / "NativeAdrenoPreempt.cpp",
                    ring / "NativeAdrenoCpInit.cpp",
                    a690.GPU / "GaokunCp.cpp",
                    a690.GPU / "GaokunGx.cpp",
                    a690.GPU / "GaokunLaunch.cpp",
                ],
            ),
        ]:
            objs = []
            for src in sources:
                obj = gen / (src.stem + ".o")
                kernel_cpp(
                    tree,
                    src,
                    obj,
                    [
                        *inc,
                        wake,
                        "-Wno-overloaded-virtual",
                        "-mgeneral-regs-only",
                        "-Wframe-larger-than=4096",
                        f"-DGK3_DEVICE={int(physical)}",
                        # Reproducible kernels: the staging directory name is random.
                        f"-ffile-prefix-map={gen}=gk3-a690-gen",
                    ],
                )
                if physical and src.name == "NativeAdrenoPublish.cpp":
                    late = gen / "NativeAdrenoPublish.late.o"
                    run(
                        "/opt/homebrew/opt/llvm/bin/llvm-objcopy",
                        "--remove-section=__DATA,__mod_init_func",
                        "--globalize-symbol=__GLOBAL__sub_I_NativeAdrenoPublish.cpp",
                        obj,
                        late,
                    )
                    obj = late
                objs.append(obj)
            lib = gen / ("libGaokunA690" + name + ".a")
            run(
                "/opt/homebrew/opt/llvm/bin/llvm-ar",
                "--format=darwin",
                "rcsD",
                lib,
                *objs,
            )
            lib.replace(out / lib.name)
    with (out / "Firmware.h").open("w") as f:
        for key, file in [
            ("gmu", "a660_gmu.bin"),
            ("sqe", "a660_sqe.fw"),
            ("zap", "qcdxkmsuc8280.mbn"),
        ]:
            p = firmware_file(file)
            require(
                digest(p) == PROFILE["firmware_sha256"][file],
                "unknown firmware " + file,
            )
            f.write(f"alignas(16) static const unsigned char {key}[]={{\n")
            data = p.read_bytes()
            for i in range(0, len(data), 48):
                f.write(",".join(map(str, data[i : i + 48])) + ",\n")
            f.write("};\n")
    extras = []
    if physical:
        import device

        # The boot collection has less than 2 MiB for the entire board
        # extension. Load the signed 2 MiB video MDT via XNU VFS like sheng.
        import iris
        iris.firmware_policy(out)

        extras = device.modules(tree, out, kernel_cpp)
    obj = out / "GaokunEntry.o"
    kernel_cpp(
        tree,
        Z / "package/GaokunEntry.cpp",
        obj,
        ["-I" + str(p) for p in (a690.GPU, a690.KIT, a690.MMU, a690.QCOM, out, pm4)]
        + [
            "-mgeneral-regs-only",
            f"-DGK3_DEVICE={int(physical)}",
            "-DGK3_CPU_METAL=" + str(int(os.environ.get("GK3_CPU_METAL") == "1")),
            "-DGK3_CLOCK_VM="
            + str(int(physical or os.environ.get("GK3_CLOCK_VM") == "1")),
        ],
    )
    resources = out / "GaokunResources.o"
    kernel_cpp(
        tree,
        Z / "package/GaokunResources.cpp",
        resources,
        ["-I" + str(p) for p in (a690.GPU, a690.KIT, a690.MMU, a690.QCOM, out)]
        + [
            "-mgeneral-regs-only",
            "-Wframe-larger-than=4096",
            f"-DGK3_DEVICE={int(physical)}",
        ],
    )
    provider = out / "GaokunProvider.o"
    kernel_cpp(
        tree,
        Z / "package/GaokunProvider.cpp",
        provider,
        ["-I" + str(p) for p in (a690.GPU, a690.KIT, a690.MMU, a690.QCOM, out)]
        + [
            "-mgeneral-regs-only",
            "-Wframe-larger-than=4096",
        ],
    )
    links = out / "GaokunLinks.o"
    kernel_cpp(
        tree,
        Z / "package/GaokunLinks.cpp",
        links,
        [
            "-mgeneral-regs-only",
            f"-DGK3_DEVICE={int(physical)}",
            f"-DGK3_MAIN={int(physical and os.environ.get('GK3_BUILD_KIND') == 'stable')}",
            wake,
            "-DGK3_VERIFIED_VM="
            + str(int(physical or os.environ.get("GK3_VERIFIED_VM") == "1")),
        ],
    )
    timers = out / "GaokunTimers.o"
    kernel_cpp(tree, Z / "package/GaokunTimers.c", timers, ["-mgeneral-regs-only"])
    # ar otherwise keeps obsolete members on a later base build.
    (out / "libGaokunEntry.a").unlink(missing_ok=True)
    run(
        "/opt/homebrew/opt/llvm/bin/llvm-ar",
        "--format=darwin",
        "rcsD",
        out / "libGaokunEntry.a",
        obj,
        resources,
        provider,
        links,
        timers,
        *extras,
    )
    print(
        "Gaokun3 A690: physical provider linked" if physical else "Gaokun3: local build"
    )


def lines(text, first, last):
    return "".join(text.splitlines(True)[first - 1 : last])


def display(tree):
    pin = kernel_src_pins()["UniXNU/UniXNU-sheng"]
    require(read("git", "-C", SHENG, "rev-parse", "HEAD") == pin, "foreign ABI recipe")

    def upstream(rel):
        return sp.check_output(["git", "-C", SHENG, "show", pin + ":" + rel]).decode()

    out = tree / "build/native-legacy-display"
    out.mkdir(parents=True, exist_ok=True)
    # Keep the 26C5035r family layouts tied to the exact Apple input.
    import tomllib

    version = release_os.BUILD if release_os.ACTIVE else release_os.BETA
    profile = tomllib.loads(
        (X / f"src/UniXNU/profiles/os/macos-27.3-{version}/profile.toml").read_text()
    )
    for fixture in ("legacy-display", "software-aes"):
        file = f"{fixture}-{version}.json"
        text = release_os.fixture(fixture) if release_os.ACTIVE else upstream("scripts/" + file)
        require(
            json.loads(text)["kernelcache_sha256"]
            == profile["kernel"]["prelink"]["kernelcache_sha256"],
            "display ABI source mismatch",
        )
        (tree / "scripts" / file).write_text(text)
    for src in ("KeyStoreProbe.cpp", "SoftwareAesProbe.cpp"):
        (out / src).write_text(upstream("package/" + src))
    body = upstream("package/LegacyDisplayProbe.cpp")
    # Leave sheng's peripheral probes out. Preserve its IOBSD publication and class lifecycle.
    body = (
        body[: body.index("extern void native_hid_input_probe(void);")]
        + """extern void native_keystore_probe(void);
extern void sheng_software_aes_probe(void);
extern void gaokun_platform_probe(void);
void native_legacy_display_late_probe(void) {
    sheng_software_aes_probe();
    native_keystore_probe();
    gaokun_platform_probe();
"""
        + body[body.index("    IOService *display=pendingLegacyDisplay;") :]
    )
    body = "".join(
        line
        for line in body.splitlines(True)
        if not any(
            t in line
            for t in (
                "LidClamshell.h",
                "sheng_backlight_display",
                "lid_display_from_swap",
            )
        )
    )
    require(
        "IOService *display=pendingLegacyDisplay" in body, "late probe context changed"
    )
    body = body.replace("sheng-fb:", "gaokun-fb:")
    # Restore the D30 value from the backed-up native_legacy_display_late_probe.
    a = body.index("            // macOS: the panel")
    b = body.index("            {", a)
    body = body[:a] + body[b:]
    body = body.replace(
        "const uint32_t dotsPerInch=294;", "const uint32_t dotsPerInch=244;"
    )
    (out / "LegacyDisplayProbe.cpp").write_text(body)
    # Keep the reviewed 26C5035r Mach-O ABI generation and every PAC check;
    # select only the display, AppleKeyStoreState, and SoftwareAES builders.
    recipe = upstream("scripts/build-gop-legacy-display-27.py")
    code = (
        lines(recipe, 1, 401)
        .replace(
            "ROOT / 'kits/sheng/LegacyDisplayProbe.cpp'",
            "OUT / 'LegacyDisplayProbe.cpp'",
        )
        .replace("ROOT / 'kits/sheng/KeyStoreProbe.cpp'", "OUT / 'KeyStoreProbe.cpp'")
    )
    code += lines(recipe, 414, 438)
    code += "\nKITS=OUT\nboard_dir=OUT/'board'\ninput_objects=[]\n"
    if os.environ.get("GK3_DEVICE") == "1" or os.environ.get("GK3_CLOCK_VM") == "1":
        from stack import ensure_source

        repo = "apple-oss-distributions/IONetworkingFamily"
        ensure_source(repo, kernel_src_pins()[repo])
        fn = f"net-ether-{version}.json"
        (tree / "scripts" / fn).write_text(release_os.fixture("net-ether") if release_os.ACTIVE else upstream("scripts/" + fn))
        shutil.copyfile(
            Z / "package/GaokunClockEthernet.cpp", out / "GaokunClockEthernet.cpp"
        )
        # Retain the original controller class size, imported method and
        # signed-slot checks. The VM uses the stock Ethernet interface.
        code += lines(recipe, 748, 760)
        code += "    ionet = Path(" + repr(str(X / "src/IONetworkingFamily")) + ")\n"
        for src in ("GaokunWifiMenu.h", "GaokunWifiMenu.inc"):
            shutil.copyfile(Z / "package" / src, out / src)
        # Same scan helpers as sheng b33607ab68f2. Keep using our pinned tree.
        for src in ("WifiScan.h", "WifiScanPolicy.h", "WifiScanResult.h"):
            (out / src).write_text(upstream("package/" + src))
        eth = lines(recipe, 765, 833).replace("ShengWifiInterface", "GaokunWifiInterface")
        code += eth.replace("ShengEthernet", "GaokunClockEthernet")
        code += "    print('GaokunClockEthernet: verified',len(eth_slots),'slots and',len(eth_used),'imports')\n"
    code += lines(recipe, 837, 885)
    code += lines(recipe, 887, 895)
    code += """
           ROOT / 'scripts' / ABI_PATH.name, keystore_source,
           ROOT / 'drivers/AppleKeyStoreState/NativeKeyStoreEvents.cpp',
           KITS / 'SoftwareAesProbe.cpp', ROOT/'drivers/SoftwareAES/NativeAES.cpp',
           ROOT/'scripts/software-aes-26C5035r.json']
"""
    code += lines(recipe, 922, 934)
    require("archive = OUT" in code and "aes_late" in code, "missing bindings")
    path = tree / "scripts/gaokun-bindings.py"
    if os.environ.get("GK3_SYSTEM_KEYCHAIN") == "1":
        from gaokun_aks import stage_keychain

        require(version == "26C62" and os.environ.get("GK3_DEVICE") == "1"
                and os.environ.get("GK3_BUILD_KIND") == "stable", "unexpected AKS build profile")
        code = stage_keychain(code, out)
    code = code.replace(release_os.BETA, version)
    compile(code, str(path), "exec")
    path.write_text(code)
    run(sys.executable, path, cwd=tree)
