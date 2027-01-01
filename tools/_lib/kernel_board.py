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
                    "GaokunAutoDrrSysctl.c"):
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
    # Gaokun external USB-C DP provider + its pure DP modules.  The display
    # archive is the existing IOMobileFramebufferLegacy driver (GopFramebuffer);
    # adding the provider there lets WindowServer enumerate it without a new
    # kext.  All files are staged so the generated recipe is self-contained.
    ext_dp = out / "dp"
    ext_dp.mkdir(parents=True, exist_ok=True)
    for src in sorted((Z / "native").glob("GaokunDp*")):
        if src.suffix in (".h", ".cpp"):
            shutil.copyfile(src, ext_dp / src.name)
    shutil.copyfile(Z / "display" / "GaokunExternalDisplay.cpp",
                    out / "GaokunExternalDisplay.cpp")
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
    # Register the GaokunExternalDisplay metaclass in the same pre/postModLoad
    # window as NativeLegacyDisplay (the provider lives in this display module).
    ext_init_decl = (
        'extern "C" void gaokun_external_display_static_init(void) '
        '__asm__("__GLOBAL__sub_I_GaokunExternalDisplay.cpp") '
        '__attribute__((weak_import));'
    )
    require(
        'extern "C" void native_legacy_display_static_init(void)' in body,
        "NativeLegacyDisplay static init declaration changed",
    )
    body = body.replace(
        'extern "C" void native_legacy_display_static_init(void) '
        '__asm__("__GLOBAL__sub_I_NativeLegacyDisplay.cpp");',
        'extern "C" void native_legacy_display_static_init(void) '
        '__asm__("__GLOBAL__sub_I_NativeLegacyDisplay.cpp");\n' + ext_init_decl,
        1,
    )
    require(
        "native_legacy_display_static_init();native_gop_presenter_static_init();" in body,
        "NativeLegacyDisplay static init call changed",
    )
    body = body.replace(
        "native_legacy_display_static_init();native_gop_presenter_static_init();",
        "native_legacy_display_static_init();"
        "if (&gaokun_external_display_static_init) "
        "gaokun_external_display_static_init();"
        "native_gop_presenter_static_init();",
        1,
    )
    # R42: publish a real disconnected connector once the primary display
    # has started. Do not put phantom EDID or a live output in the boot DT.
    primary_ready = "finishUnitScalePolicy(true);"
    require(body.count(primary_ready) == 1, "external display boot hook changed")
    body = 'extern "C" void gaokun_dp_register_offline(void);\n' + body
    body = body.replace(primary_ready, primary_ready + "\n                        gaokun_dp_register_offline();", 1)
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
    # Compile our external-DP provider into the display archive.  On stable
    # device builds (GK3_DEVICE=1), GaokunCoverPhy.cpp already compiles the
    # pure DP modules via GaokunDpKernel.inc, so only link them here when
    # building without GaokunCoverPhy to avoid duplicate GaokunDp symbols.
    code += f"\n_ext_dp_inline_in_device = {os.environ.get('GK3_DEVICE') == '1'!r}\n"
    code += r"""
# Gaokun external USB-C DP provider (IOMobileFramebufferLegacy subclass).
_ext_dp_sources = [] if _ext_dp_inline_in_device else [OUT / 'dp' / n for n in (
    'GaokunDpDpu.cpp', 'GaokunDpVideo.cpp', 'GaokunDpStream.cpp',
    'GaokunDpLink.cpp', 'GaokunDpMainlink.cpp', 'GaokunDpDisplay.cpp',
    'GaokunDpProvider.cpp')]
_ext_dp_inc = ('-Oz', '-I', str(OUT), '-I', str(OUT / 'dp'),
               '-I', str(ROOT / 'drivers/GopFramebuffer'),
               '-Wno-unused-function', '-Wno-sign-compare',
               '-Wno-missing-field-initializers')
_ext_dp_inc_hidden = (*_ext_dp_inc, '-fvisibility=hidden')
_ext_dp_objects = []
for _src in _ext_dp_sources:
    _obj = OUT / ('GaokunExt_' + _src.stem + '.o')
    compile_cpp(_src, _obj, _ext_dp_inc_hidden)
    _ext_dp_objects.append(_obj)
_ext_obj = OUT / 'GaokunExternalDisplay.o'
compile_cpp(OUT / 'GaokunExternalDisplay.cpp', _ext_obj, _ext_dp_inc)
_ext_late = OUT / 'GaokunExternalDisplay.late.o'
run([llvm / 'llvm-objcopy', '--remove-section=__DATA,__mod_init_func',
     '--globalize-symbol=__GLOBAL__sub_I_GaokunExternalDisplay.cpp',
     _ext_obj, _ext_late])
# Verify the subclass vtable exactly mirrors the original 483 slots, with each
# entry signed for the original pointer-authentication diversity. Add any
# original-family bindings that NativeLegacyDisplay did not already import.
_ext_raw = _ext_obj.read_bytes()
_ext_found = object_symbols(_ext_raw)
_ext_vt = '__ZTV21GaokunExternalDisplay'
_ext_own = ('__ZN21GaokunExternalDisplay', '__ZNK21GaokunExternalDisplay')
_ext_entries = object_vtable(_ext_raw, _ext_found, _ext_vt, len(slots) + 1)
require(all(_ext_entries[:len(slots)]) and not _ext_entries[len(slots)],
        f'{_ext_vt}: exact {len(slots)}-entry IOMobileFramebufferLegacy vtable')
_ext_new_bindings = {}
_ext_owned = []
for _i, (_name, _word) in enumerate(_ext_entries[:len(slots)]):
    require(_word >> 63 and _word >> 48 & 1 and _word >> 49 & 3 == 0
            and (_word >> 32) & 0xffff == slots[_i][1],
            f'{_ext_vt} slot {_i} ({_name}) diversity {slots[_i][1]:#x}')
    if _name.startswith(_ext_own):
        _ext_owned.append(_i)
    elif '25IOMobileFramebufferLegacy' in _name:
        require(_i not in pure, f'{_ext_vt}: unresolved abstract slot {_i}')
        _target = slots[_i][0] + slide
        if _name in bindings:
            require(bindings[_name] == _target,
                    f'{_ext_vt} slot {_i} ({_name}) original target mismatch')
        else:
            bindings[_name] = _target
            _ext_new_bindings[_name] = _target
require(pure <= set(_ext_owned), f'{_ext_vt}: pure ABI slots not implemented')
_ext_undef = {n for n, _, k in _ext_found if k == 1 and 'IOMobileFramebufferLegacy' in n}
require(_ext_undef <= set(bindings),
        f'{_ext_vt}: unbound original imports: ' + ', '.join(sorted(_ext_undef - set(bindings))))
if _ext_new_bindings:
    _ext_text, _ext_addr = '.text\n.p2align 2\n', ''
    for _name, _va in sorted(_ext_new_bindings.items()):
        if _name.endswith('10gMetaClassE') or _name.startswith('__ZTV'):
            _ext_addr += f'.globl {_name}\n.set {_name}, {_va:#x}\n'
        else:
            _ext_addr += f'.globl {_name}.original\n.set {_name}.original, {_va:#x}\n'
            _ext_text += f'.globl {_name}\n{_name}:\n bti c\n b {_name}.original\n'
    (OUT / 'gaokun-ext-bindings.S').write_text(_ext_text)
    (OUT / 'gaokun-ext-addresses.S').write_text(_ext_addr)
    for _stem in ('gaokun-ext-bindings', 'gaokun-ext-addresses'):
        run(['xcrun', 'clang', '-target', TRIPLE, '-isysroot', sdk, '-c',
             str(OUT / (_stem + '.S')), '-o', str(OUT / (_stem + '.o'))])
    input_objects += [OUT / 'gaokun-ext-bindings.o', OUT / 'gaokun-ext-addresses.o']
input_objects += [*_ext_dp_objects, _ext_late]
print(f'Gaokun external display: {len(_ext_dp_objects) + 1} objects')
"""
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
