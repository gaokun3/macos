"""Build only a local 26C5035r development kernel. No installation, hardware access or ESP export."""

import argparse
import json
import os
import re
import shutil
import struct
import sys
import tempfile
import tomllib
from pathlib import Path

from d30 import HASH, PROFILE, digest, require
from native_releases import ORDERED_SMP
from stack import R, U, X, ensure_source, link, read, run

Z = R / "board/gaokun3"
C = X / "gaokun3"
S = C / "gaokun3/macos-27.3-26C5035r/gaokun3_macos"
KERNEL = S / "kernel/kernel.macho"
BASE = "macos-27.3-26C5035r"
OS = (
    tomllib.loads((U / "profiles/os" / BASE / "profile.toml").read_text())
    if (U / "profiles/os" / BASE / "profile.toml").exists()
    else None
)
CACHE = C / "ipsw/26C5035r/kernelcache.decompressed"
DEF = "gaokun3_macos_defconfig"
T = S / "tree"


def configure():
    global OS
    C.mkdir(parents=True, exist_ok=True)
    repos = json.loads((R / "sources.json").read_text())
    for name in [
        "UniXNU/UniXNU",
        "UniXNU/UniXNU-sheng",
        "UniXNU/Adreno740",
        "xVanTuring/Adreno650",
        "xVanTuring/UniXNU-pipa",
        "grayawa/Gaokun3-UniXNU",
        "MisaZhu/ewokos.hardwares",
    ]:
        ensure_source(name, repos[name])
    OS = tomllib.loads((U / "profiles/os" / BASE / "profile.toml").read_text())
    for file in ["a660_gmu.bin", "a660_sqe.fw", "qcdxkmsuc8280.mbn"]:
        p = R / ".local/firmware" / file
        require(
            p.is_file() and digest(p) == PROFILE["firmware_sha256"][file],
            f"Board firmware missing or changed: {file}",
        )
    link(X / "kits", U / "kits")
    run(
        "git",
        "-C",
        U,
        "submodule",
        "update",
        "--init",
        "--depth=1",
        "--jobs",
        "4",
        "--",
        "kits/ArmSmmu4K",
        "kits/AdrenoPM4",
        "kits/AdrenoFirmware",
        "kits/VerifiedRoot",
        "drivers/VirtioMmioBlock",
    )
    run(U / "unixnu", "defconfig", DEF, "-D", Z, "--out", C, cwd=U)
    run(U / "unixnu", "fetch", "-D", Z, "--out", C, cwd=U)
    if not CACHE.is_file() or len(list(CACHE.parent.glob("*.trustcache.json"))) != 3:
        run(
            U / "unixnu",
            "ipsw",
            "fetch",
            "-D",
            Z,
            "--out",
            C,
            cwd=U,
            env={**os.environ, "UNIXNU_IPSW_JOBS": "6"},
        )
    require(
        digest(CACHE) == OS["kernel"]["prelink"]["kernelcache_sha256"],
        "unrecognized kernelcache",
    )


def armcpu():
    # Apply the board patch only to an independent copy of the exact pinned submodule.
    src = U / "drivers/ArmCpu"
    patch = Z / "patches/armcpu/register-order.patch"
    rev = read("git", "-C", U, "rev-parse", "HEAD:drivers/ArmCpu")
    require(
        read("git", "-C", src, "rev-parse", "HEAD") == rev, "ArmCpu checkout mismatch"
    )
    require(
        not read("git", "-C", src, "status", "--porcelain"), "dirty upstream ArmCpu"
    )
    irq = Z / "patches/armcpu/gpu-exclusive.patch"
    startup = Z / "patches/armcpu/gaokun-startup.patch"
    physical = os.environ.get("GK3_DEVICE") == "1"
    suffix = "-" + digest(startup)[:12] if physical else ""
    ordered = (
        Z / "patches/armcpu/ordered-online.patch"
        if physical and os.environ.get("GK3_BUILD_KIND") in ORDERED_SMP
        else None
    )
    cover = (
        Z / "patches/armcpu/cover-masked.patch"
        if ordered and os.environ["GK3_BUILD_KIND"] == "stable"
        else None
    )
    if cover:
        suffix += "-" + digest(cover)[:12]
    if ordered:
        suffix += "-" + digest(ordered)[:12]
    dest = C / (
        "ArmCpu-" + rev[:9] + "-" + digest(patch)[:12] + "-" + digest(irq)[:12] + suffix
    )
    with tempfile.TemporaryDirectory(dir=C) as temp:
        stage = Path(temp) / "ArmCpu"
        shutil.copytree(
            src, stage, ignore=shutil.ignore_patterns(".git", "__pycache__")
        )
        run("git", "apply", "--no-index", patch, irq, cwd=stage)
        if physical:
            run("git", "apply", "--no-index", startup, cwd=stage)
        if ordered:
            run("git", "apply", "--no-index", ordered, cwd=stage)
        if cover:
            run("git", "apply", "--no-index", cover, cwd=stage)
        if not dest.exists():
            stage.rename(dest)
        else:

            def tree_hash(base):
                return {
                    str(p.relative_to(base)): digest(p)
                    for p in base.rglob("*")
                    if p.is_file()
                }

            require(tree_hash(dest) == tree_hash(stage), "local CPU source modified")
    return dest


def scaled_gop():
    src = U / "drivers/GopFramebuffer"
    rev = read("git", "-C", U, "rev-parse", "HEAD:drivers/GopFramebuffer")
    require(
        read("git", "-C", src, "rev-parse", "HEAD") == rev
        and not read("git", "-C", src, "status", "--porcelain"),
        "GOP sources changed",
    )
    patch = Z / "display/scale.patch"
    header = Z / "display/GaokunScale.h"
    physical = os.environ.get("GK3_DEVICE") == "1"
    rotate = Z / "display/landscape.patch"
    extra = Z / "display/GaokunLandscape.h"
    fence = Z / "display/producer-fence.patch"
    suffix = (
        ("-native-" + digest(rotate)[:10] + digest(extra)[:10] + digest(fence)[:10])
        if physical
        else ""
    )
    wake = (
        Z / "display/interrupt-wake.patch"
        if physical and os.environ.get("GK3_BUILD_KIND") == "display-irq"
        else None
    )
    color = (
        Z / "display/hw-color.patch"
        if physical and os.environ.get("GK3_BUILD_KIND") == "stable"
        else None
    )
    if color:
        parallel = Z / "display/parallel-present.patch"
        gpu_fence = Z / "display/gpu-fence.patch"
        interface = Z / "display/GaokunParallel.h"
        scanout = Z / "display/GaokunScanout.h"
        suffix += (
            "-"
            + digest(color)[:10]
            + digest(parallel)[:10]
            + digest(gpu_fence)[:10]
            + digest(interface)[:10]
            + digest(scanout)[:10]
        )
    if wake:
        suffix += "-" + digest(wake)[:10]
    path = C / (
        "GopFramebuffer-"
        + rev[:9]
        + "-"
        + digest(patch)[:10]
        + digest(header)[:10]
        + suffix
    )
    with tempfile.TemporaryDirectory(dir=C) as temp:
        stage = Path(temp) / "GopFramebuffer"
        shutil.copytree(
            src, stage, ignore=shutil.ignore_patterns(".git", "__pycache__")
        )
        run("git", "apply", "--no-index", patch, cwd=stage)
        shutil.copyfile(header, stage / header.name)
        if physical:
            run("git", "apply", "--no-index", rotate, cwd=stage)
            run("git", "apply", "--no-index", fence, cwd=stage)
            if color:
                run("git", "apply", "--no-index", color, cwd=stage)
                run("git", "apply", "--no-index", parallel, cwd=stage)
                run("git", "apply", "--no-index", gpu_fence, cwd=stage)
                shutil.copyfile(interface, stage / interface.name)
                shutil.copyfile(scanout, stage / scanout.name)
            if wake:
                run("git", "apply", "--no-index", wake, cwd=stage)
            shutil.copyfile(extra, stage / extra.name)
        if not path.exists():
            stage.rename(path)
        else:

            def inventory(base):
                return {
                    str(p.relative_to(base)): digest(p)
                    for p in base.rglob("*")
                    if p.is_file()
                }

            require(inventory(path) == inventory(stage), "GOP staging mismatch")
    return path


def kernel(*, prepared=False):
    if not prepared:
        configure()
    check_adt()
    cpu = armcpu()
    gop = (
        scaled_gop()
        if os.environ.get("GK3_SCALE_VM") == "1" or os.environ.get("GK3_DEVICE") == "1"
        else None
    )
    run(
        U / "unixnu",
        "kernel",
        "-D",
        Z,
        "--out",
        C,
        "-j",
        "10",
        "--kernelcache",
        CACHE,
        "--local-module",
        f"driver:ArmCpu={cpu}",
        *(["--local-module", f"driver:GopFramebuffer={gop}"] if gop else []),
        cwd=U,
    )
    if gop:
        require(
            (T / "drivers/GopFramebuffer").resolve() == gop.resolve(),
            "wrong GOP checkout",
        )
    require(
        (T / "drivers/ArmCpu").resolve() == cpu.resolve(), "incorrect ArmCpu selected"
    )
    print(json.dumps(inspect_kernel(), indent=2))


def build_loader():
    bins = C / "clang"
    bins.mkdir(parents=True, exist_ok=True)
    for name in [
        "clang",
        "llvm-lib",
        "llvm-rc",
        "llvm-ar",
        "llvm-objcopy",
        "lld-link",
        "llvm-objdump",
    ]:
        src = (
            Path("/opt/homebrew/opt")
            / ("lld" if name == "lld-link" else "llvm")
            / "bin"
            / name
        )
        require(src.is_file(), f"missing {src}")
        if not (bins / name).exists():
            (bins / name).symlink_to(src)
        require((bins / name).resolve() == src.resolve(), "unexpected local compiler")
    (edk,) = (C / "feeds").glob("mu_basecore-*")
    require(
        read("git", "-C", edk, "rev-parse", "HEAD")
        == tomllib.loads((Z / "unixnu.lock").read_text())["source"]["edk2"]["commit"],
        "edk pin mismatch",
    )
    output = C / "edkbuild"
    output.mkdir(exist_ok=True)
    run(
        "bash",
        U / "package/build.sh",
        "-b",
        "RELEASE",
        cwd=U,
        env={
            **os.environ,
            "UNIXNU_EDK2": str(edk),
            "UNIXNU_BUILD_DIR": str(output),
            "CLANG_BIN": str(bins) + "/",
            "JOBS": "8",
        },
    )


def hvf_loader(cache=False):
    """Use the upstream EL1 driver in its own workspace, never the physical EFI."""
    src = U / "drivers/DarwinBoot"
    rev = read("git", "-C", U, "rev-parse", "HEAD:drivers/DarwinBoot")
    require(
        read("git", "-C", src, "rev-parse", "HEAD") == rev, "DarwinBoot pin mismatch"
    )
    require(
        not read("git", "-C", src, "status", "--porcelain"), "dirty upstream DarwinBoot"
    )
    (edk,) = (C / "feeds").glob("mu_basecore-*")
    conf = C / "edkbuild/Build/Conf"
    require(conf.is_dir(), "build the menu first")
    with tempfile.TemporaryDirectory(dir=C) as tmp:
        work = Path(tmp)
        driver = work / "drivers/DarwinBoot"
        shutil.copytree(
            src, driver, ignore=shutil.ignore_patterns(".git", "__pycache__")
        )
        run(
            "git",
            "apply",
            "--no-index",
            Z / "patches/darwinboot/virtual-16k.patch",
            cwd=driver,
        )
        if cache:
            source = driver / "DarwinBootPkg/Driver/DarwinBoot.c"
            old = source.read_text()
            check = "TreePath, SIZE_128MB, &Policies, &PolicySize"
            require(old.count(check) == 1, "policy loader size guard")
            source.write_text(
                old.replace(
                    check, "TreePath, SIZE_128MB + SIZE_2MB, &Policies, &PolicySize"
                )
            )
        link(work / "package", U / "package")
        link(work / "scripts/build-darwinboot.sh", U / "scripts/build-darwinboot.sh")
        shutil.copytree(
            conf, work / "Build/Conf", ignore=shutil.ignore_patterns(".cache")
        )
        run(
            "bash",
            work / "scripts/build-darwinboot.sh",
            cwd=work,
            env={
                **os.environ,
                "UNIXNU_EDK2": str(edk),
                "CONF_PATH": str(work / "Build/Conf"),
                "CLANG_BIN": str(C / "clang") + "/",
                "TARGET": "DEBUG",
                "JOBS": "8",
            },
        )
        image = work / "build/DarwinBoot/DEBUG_CLANGPDB/AARCH64/DarwinBoot.efi"
        image.replace(
            C / ("DarwinBoot-HVF-SystemOS.efi" if cache else "DarwinBoot-HVF.efi")
        )


def props(blob):
    all_nodes = {}

    def visit(index, parent, depth=0):
        require(depth <= 24 and index + 8 <= len(blob), "truncated ADT")
        count, children = struct.unpack_from("<II", blob, index)
        index += 8
        values = {}
        for _ in range(count):
            name, n = struct.unpack_from("<32sI", blob, index)
            index += 36
            n &= 0x7FFFFFFF
            key = name.rstrip(b"\0").decode()
            require(key not in values and index + n <= len(blob), "invalid ADT entry")
            values[key] = blob[index : index + n]
            index += (n + 3) & ~3
        path = parent + "/" + values["name"].rstrip(b"\0").decode()
        require(path not in all_nodes, "duplicate ADT node")
        all_nodes[path] = values
        for _ in range(children):
            index = visit(index, path, depth + 1)
        return index

    require(visit(0, "") == len(blob), "ADT size")
    return all_nodes


def check_adt():
    sys.path.insert(0, str(U / "scripts"))
    from unixnu.devicetree import generate
    from unixnu.profiles import merge

    board = tomllib.loads((Z / "board.toml").read_text())
    dtb = C / "gaokun3.dtb"
    run(
        "dtc",
        "-I",
        "dts",
        "-O",
        "dtb",
        "-i",
        X / "src/Gaokun3-UniXNU/UniXNU-sc8280xp-common/dts",
        Z / "dts/gaokun3.dts",
        "-o",
        dtb,
    )
    key = "EFI/UniXNU/Payloads/kernel-test.macho.adt"
    backup = max((R / ".local/backups").glob("D30-Screen-*")) / key
    require(digest(backup) == HASH[key], "reference ADT mismatch")
    before = props(backup.read_bytes())
    candidate = props(
        generate(dtb, merge(OS, board), unique_chip_id="1", trust=True, addon=True)
    )
    path = "/device-tree/chosen"
    for key in ["random-seed", "unique-chip-id"]:
        require(
            len(before[path][key]) == len(candidate[path][key]),
            "identity or seed width",
        )
        del before[path][key], candidate[path][key]
    require(
        before == candidate, "D30 ADT differs beyond random seed and device identity"
    )
    mpidrs = [
        int.from_bytes(n["reg"], "little")
        for p, n in candidate.items()
        if p.startswith("/device-tree/cpus/cpu")
    ]
    require(
        mpidrs == [int(i, 16) for i in PROFILE["macos"]["mpidrs"]],
        "unexpected topology",
    )
    ram = int.from_bytes(candidate[path]["darwinboot-memory-size"], "little")
    require(ram == PROFILE["macos"]["memory_bytes"], "wrong memory window")
    return {
        "nodes": len(candidate),
        "cpu_affinity": [hex(m) for m in mpidrs],
        "owned_bytes": ram,
        "match": "all D30 properties except unique-chip-id and random-seed; not a deployment ADT",
    }


def inspect_kernel():
    report = json.loads((S / "kernel/kernel.json").read_text())
    require(
        report["inputs"]["kernelcache_sha256"]
        == OS["kernel"]["prelink"]["kernelcache_sha256"]
        == digest(CACHE),
        "wrong reference",
    )
    require(
        report["candidate_sha256"] == digest(KERNEL)
        and report["mapping_complete"]
        and not report["allow_missing"],
        "bad kernel report",
    )
    require(not report["missing"] and not report["stubbed"], "prelink unresolved")
    asm = (
        T / "build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/osfmk/DEVELOPMENT/assym.s"
    ).read_text()
    for name, value in [("PGBYTES", 16384), ("PGSHIFT", 14)]:
        require(re.search(rf"^#define\s+{name}\s+{value}$", asm, re.MULTILINE), name)
    nm = read("/opt/homebrew/opt/llvm/bin/llvm-nm", "--defined-only", KERNEL)
    symbols = {
        n: addr
        for addr, n in re.findall(r"^([a-f0-9]+) [TDS] (\S+)$", nm, re.MULTILINE)
    }
    needed = [
        "_gaokun_platform_probe",
        "_gaokun_check_timers",
        "_gaokun_timer_fired",
        "_A690GmuColdStart",
        "_A690GmuPowerGx",
        "_unixnu_kernel_stack_shift",
        "_native_legacy_display_late_probe",
        "__ZN6gaokun7prepareERNS_6DeviceERKNS_6InputsE",
        "__ZN6gaokun8startKitERNS_6DeviceERNS_8PlatformE",
        "__ZN16NativeAdrenoRing11submitWordsEPKjmjbbPj",
    ]
    require(all(n in symbols for n in needed), "missing kernel entry points")
    return {
        "darwin": OS["os"]["darwin"],
        "xnu": OS["os"]["xnu_version"],
        "build": OS["ipsw"]["build"],
        "sha256": digest(KERNEL),
        "bytes": KERNEL.stat().st_size,
        "page_bytes": 16384,
        "closure_count": len(report["closure"]),
        "kernelcache": digest(CACHE),
        "missing": len(report["missing"]),
        "prelink_stubs": len(report["stubbed"]),
        "runtime_qualified": report["runtime_qualified"],
        "prelink_loadable": report["loadable"],
        "symbols": {n: symbols[n] for n in needed},
        "board_adt": check_adt(),
    }


def record():
    """Match each QMP capture to its tested bytes and check the local boot boundary."""
    data = inspect_kernel()
    boots = []
    for n in (2, 7):
        work = C / "qemu" / f"rebuild-{n}-hvf-no-text"
        r = json.loads((work / "result.json").read_text())
        boot = work / "stage/EFI/UniXNU"
        require(
            r["cpus"] == n
            and r["sha256"] == data["sha256"] == digest(boot / "Payloads/kernel.macho"),
            "stale QEMU capture",
        )
        require(
            r["hand_off"] and r["root_wait"] and not r["panic"],
            "boot regression",
        )
        require(
            r["armcpu_gic_ready"] == 1
            and r["software_aes"]
            and r["native_legacy_stage"] == 10
            and r["page_size"] == 16384,
            "driver regression",
        )
        require(
            r["armcpu_smp_step"][1:n] == [7] * (n - 1)
            and not any(r["armcpu_smp_fail"][:n]),
            "SMP stages",
        )
        require(
            all(r["armcpu_core_timer"][:n]) and all(r["armcpu_core_sgi"][:n]),
            "SMP interrupts",
        )
        mask = (1 << n) - 1
        require(
            r["timer_test"] == {"armed": mask, "fired": mask, "wrong": 0},
            "local timer mismatch",
        )
        require(
            r["accelerator"] == "hvf"
            and r["clock"] == "host"
            and not r["framebuffer_text"]
            and r["boot_el"] == 1
            and r["sample_seconds"] >= (42 if n == 2 else 50)
            and r["debug_capacity"] > 0
            and r["panic_bytes"] == (work / "panic.log").stat().st_size == 0,
            "unexpected VM settings",
        )
        require(
            r["affinities"] == list(range(n))
            and r["processor_count"] == r["processor_avail_count"] == n
            and r["armcpu_smp_running"] == n - 1
            and r["preparation"]
            == "offline status=0 tables=21/4111 votes=9/3 zap=6708 submitted=0",
            "missing startup check",
        )
        r["log_sha256"] = digest(work / "xnu.log")
        r["virtual_adt_sha256"] = digest(boot / "Payloads/kernel.macho.adt")
        r["loader_sha256"] = digest(boot / "Drivers/DarwinBoot.efi")
        require(
            r["loader_sha256"] == digest(C / "DarwinBoot-HVF.efi"),
            "incorrect EL1 loader",
        )
        r["lines"] = [
            line
            for line in (work / "xnu.log").read_text().splitlines()
            if any(
                k in line
                for k in [
                    "GaokunA690: offline",
                    "arm_cpu_init(): cpu ",
                    "SoftwareAES: IOAESAccelerator registered",
                    "Waiting on <dict",
                ]
            )
        ][:12]
        boots.append(r)
    data["tests"] = boots
    data["board_config_sha256"] = digest(Z / "board.toml")
    data["lock_sha256"] = digest(Z / "unixnu.lock")
    data["qemu"] = read("qemu-system-aarch64", "--version").splitlines()[0]
    data["darwinboot_source"] = read(
        "git", "-C", U, "rev-parse", "HEAD:drivers/DarwinBoot"
    )
    data["darwinboot_alignment_patch"] = digest(
        Z / "patches/darwinboot/virtual-16k.patch"
    )
    data["scope"] = (
        "QEMU virt HVF on Apple Silicon at EL1, 2 GiB RAM, synthetic ADT and 1 GiB kernel window. No APFS root, hardware GPU submission or tablet boot. See kernel-controls.json for failed trials including TCG at EL2."
    )
    reference = "EFI/UniXNU/Payloads/kernel-test.macho"
    backup = max((R / ".local/backups").glob("D30-Screen-*")) / reference
    require(digest(backup) == HASH[reference], "D30 reference changed")

    def names(p):
        output = read("/opt/homebrew/opt/llvm/bin/llvm-nm", "--defined-only", p)
        return set(re.findall(r"^[a-f0-9]+ [TDS] (\S+)$", output, re.MULTILINE))

    prior, current = names(backup), names(KERNEL)
    markers = [
        "_gaokun_nvme_probe",
        "_gaokun_smmu_map_iova32_pages",
        "_gaokun_log_panic",
        "_gaokun_isa_emu_sleh",
        "_gaokun_clock_interface_probe",
        "_gaokun_cpu_metal_probe",
        "_gaokun_i2c_touch_probe",
        "_gaokun_usb_probe",
        "_gaokun_directory_seed",
    ]
    data["d30_reference_sha256"] = HASH[reference]
    data["d30_entry_points_not_in_candidate"] = [
        k for k in markers if k in prior and k not in current
    ]
    data["device_ready"] = False
    data["missing_hardware_paths"] = [
        "D30 NVMe transport and protection",
        "APFS root integration",
        "board ISA emulation and desktop clock service",
        "touch, panel rotation and cover",
        "A690 platform owner and hardware scanout",
        "p5 boot journal",
    ]
    out = R / "evidence/kernel.json"
    pending = out.with_suffix(".tmp")
    pending.write_text(json.dumps(data, indent=2) + "\n")
    pending.replace(out)
    print(
        "PASS two and seven virtual CPUs, 16K, exact D30 ADT comparison and offline GPU preparation"
    )


if __name__ == "__main__":
    os.umask(0o077)
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument(
        "step", choices=["kernel", "loader", "hvf-loader", "inspect", "adt", "report"]
    )
    args = ap.parse_args()
    if args.step == "kernel":
        kernel()
    elif args.step == "loader":
        build_loader()
    elif args.step == "hvf-loader":
        hvf_loader()
    elif args.step == "report":
        record()
    elif args.step == "adt":
        print(check_adt())
    else:
        print(json.dumps(inspect_kernel(), indent=2))
