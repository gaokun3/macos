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
from paths import firmware_file, kernel_src_pins
from stack import R, U, X, ensure_source, link, read, run

Z = R / "board/gaokun3"
C = X / "gaokun3"
import release_apfs as release
BUILD = release.BUILD if release.ACTIVE else release.BETA
BASE = "macos-27.3-" + BUILD
S = C / "gaokun3" / BASE / "gaokun3_macos"
KERNEL = S / "kernel/kernel.macho"
OS = (
    tomllib.loads((U / "profiles/os" / BASE / "profile.toml").read_text())
    if (U / "profiles/os" / BASE / "profile.toml").exists()
    else None
)
CACHE = C / "ipsw" / BUILD / "kernelcache.decompressed"
DEF = "gaokun3_macos_defconfig"
T = S / "tree"


def configure():
    global OS
    C.mkdir(parents=True, exist_ok=True)
    repos = kernel_src_pins()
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
        p = firmware_file(file)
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
        wake = Z / "patches/armcpu/wake-lines.patch"
        suffix += "-" + digest(wake)[:12]
        nap = Z / "patches/armcpu/nap.patch"
        suffix += "-" + digest(nap)[:12]
        cpu8 = Z / "patches/armcpu/cpu8.patch"
        suffix += "-" + digest(cpu8)[:12]
        spi_spread = Z / "patches/armcpu/spi-spread.patch"
        spi_header = Z / "patches/armcpu/GaokunSpiSpread.h"
        suffix += "-" + digest(spi_spread)[:12] + digest(spi_header)[:12]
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
            run("git", "apply", "--no-index", cpu8, cwd=stage)
            shutil.copyfile(spi_header, stage / spi_header.name)
            run("git", "apply", "--no-index", spi_spread, cwd=stage)
            run("git", "apply", "--no-index", wake, cwd=stage)
            run("git", "apply", "--no-index", nap, cwd=stage)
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
    dcvs_fence = Z / "display/dcvs-fence-complete.patch"
    suffix = (
        ("-native-" + digest(rotate)[:10] + digest(extra)[:10] + digest(fence)[:10] + digest(dcvs_fence)[:10])
        if physical
        else ""
    )
    wake = (
        Z / "display/interrupt-wake.patch"
        if physical and os.environ.get("GK3_BUILD_KIND") in ("display-irq", "stable")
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
        trace = Z / "display/frame-trace.patch"
        interface = Z / "display/GaokunParallel.h"
        scanout = Z / "display/GaokunScanout.h"
        suffix += (
            "-"
            + digest(color)[:10]
            + digest(parallel)[:10]
            + digest(gpu_fence)[:10]
            + digest(trace)[:10]
            + digest(interface)[:10]
            + digest(scanout)[:10]
        )
    if wake:
        suffix += "-" + digest(wake)[:10]
    if color:
        live = Z / "display/live-rotate.patch"
        dispatch = Z / "display/swap-dispatch.patch"
        dispatch_header = Z / "display/GaokunSwapDispatch.h"
        suffix += "-" + digest(live)[:10] + digest(dispatch)[:10] + digest(dispatch_header)[:10]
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
                run("git", "apply", "--no-index", trace, cwd=stage)
                shutil.copyfile(interface, stage / interface.name)
                shutil.copyfile(scanout, stage / scanout.name)
            if wake:
                run("git", "apply", "--no-index", wake, cwd=stage)
            if color:
                run("git", "apply", "--no-index", live, cwd=stage)
                run("git", "apply", "--no-index", dispatch, cwd=stage)
                shutil.copyfile(dispatch_header,stage / dispatch_header.name)
            run("git", "apply", "--no-index", dcvs_fence, cwd=stage)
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


# ArmDTPlatform::getGMTTimeOfDay() parses XNU's version[] expecting POSIX C-locale date(1)
# output (e.g. "Mon Dec 28 09:30:00 CST 2026"). A localized macOS build host (e.g. zh_CN)
# produces a date string that versionSeconds() cannot parse, collapsing the boot clock floor
# to 1970-01-01 and causing airportd to latch Auto-Join as DisabledBySystem on every boot.
POSIX_VERSION_DATE_RE = re.compile(
    rb"Kernel Version \d+\.\d+\.\d+: [A-Za-z]+ "
    rb"(?:Jan|Feb|Mar|Apr|May|Jun|Jul|Aug|Sep|Oct|Nov|Dec)\s+\d{1,2} "
    rb"\d{2}:\d{2}:\d{2} \S+ (?:20[2-9]\d|[2-9]\d{3});"
)
DEV_VERSION_RE = re.compile(rb"Darwin Kernel Version [^\x00]*DEVELOPMENT_ARM64[^\x00]*")


def xnu_build_env(base=None):
    env = dict(os.environ if base is None else base)
    env["LC_ALL"] = "C"
    env["LANG"] = "C"
    return env


def has_posix_version_date(blob):
    return bool(POSIX_VERSION_DATE_RE.search(blob))


def has_posix_dev_kernel_version(blob):
    matches = DEV_VERSION_RE.findall(blob)
    return bool(matches) and all(has_posix_version_date(m) for m in matches)


def purge_non_posix_xnu_version(obj_dir):
    """Drop cached version.c/version.o if an earlier build ran under a non-C locale."""
    version_c = obj_dir / "version.c"
    if version_c.is_file() and not has_posix_version_date(version_c.read_bytes()):
        for name in ("version.c", "version.o", "version.o.json", "version.d"):
            (obj_dir / name).unlink(missing_ok=True)


XNU_ASSERTION_STAMP = ".xnu-assertions-mode"
XNU_MACH_ASSERT_HEADERS = (
    "osfmk/DEVELOPMENT/mach_assert.h",
    "bsd/DEVELOPMENT/mach_assert.h",
    "iokit/DEVELOPMENT/mach_assert.h",
)
XNU_IOKIT_CFLAGS = "iokit/DEVELOPMENT/.CFLAGS"
XNU_BSD_CFLAGS = "bsd/DEVELOPMENT/.CFLAGS"
_MACH_ASSERT_LINE_RE = re.compile(r"^#define\s+MACH_ASSERT\s+([01])\s*$", re.MULTILINE)


def series_entries(series_path):
    if not series_path.is_file():
        return []
    return [
        line.strip()
        for line in series_path.read_text().splitlines()
        if line.strip() and not line.strip().startswith("#")
    ]


def assertions_enabled_for_series(series_path):
    return "dev-no-assertions.patch" not in series_entries(series_path)


def detected_xnu_assertion_mode(obj_dir):
    """Return '1' (assertions on), '0' (assertions off), or None if absent/mixed."""
    if not obj_dir.is_dir():
        return None
    stamp = obj_dir / XNU_ASSERTION_STAMP
    if not stamp.is_file():
        return None
    val = stamp.read_text().strip()
    if val not in ("0", "1"):
        return None
    modes = {val}
    for rel in XNU_MACH_ASSERT_HEADERS:
        hdr = obj_dir / rel
        if not hdr.is_file():
            return None
        m = _MACH_ASSERT_LINE_RE.search(hdr.read_text(errors="replace"))
        if not m:
            return None
        modes.add(m.group(1))
    iokit_cf = obj_dir / XNU_IOKIT_CFLAGS
    if not iokit_cf.is_file():
        return None
    iokit_text = iokit_cf.read_text(errors="replace")
    has_io1 = "-DIOASSERT=1" in iokit_text
    has_io0 = "-DIOASSERT=0" in iokit_text
    if has_io1 == has_io0:
        return None
    modes.add("1" if has_io1 else "0")
    bsd_cf = obj_dir / XNU_BSD_CFLAGS
    if not bsd_cf.is_file():
        return None
    bsd_text = bsd_cf.read_text(errors="replace")
    modes.add("1" if "-DPROC_REF_DEBUG" in bsd_text else "0")
    return next(iter(modes)) if len(modes) == 1 else None


def sync_xnu_assertion_mode(xnu_build_dir, *, assertions):
    """Purge cached XNU objects/headers when switching assertion modes."""
    expected = "1" if assertions else "0"
    ios_obj = xnu_build_dir / "ios-obj/DEVELOPMENT_ARM64_BCM2837"
    host_obj = xnu_build_dir / "obj/DEVELOPMENT_ARM64_BCM2837"
    if not ios_obj.exists():
        return False
    if detected_xnu_assertion_mode(ios_obj) == expected:
        return False
    shutil.rmtree(ios_obj)
    if host_obj.exists():
        shutil.rmtree(host_obj)
    for stale in (
        xnu_build_dir / "ios-obj/.mach_kernel.timestamp",
        xnu_build_dir / "ios-obj/.symbolset.timestamp",
    ):
        stale.unlink(missing_ok=True)
    return True


def verify_xnu_assertion_artifacts(obj_dir, *, assertions):
    """Verify generated XNU assertion headers and compiler flags match the selected mode."""
    expected = 1 if assertions else 0
    for rel in XNU_MACH_ASSERT_HEADERS:
        hdr = obj_dir / rel
        require(hdr.is_file(), f"missing generated {rel}")
        m = _MACH_ASSERT_LINE_RE.search(hdr.read_text(errors="replace"))
        require(
            m is not None and int(m.group(1)) == expected,
            f"{rel} has unexpected MACH_ASSERT (expected {expected})",
        )
    iokit_cf = obj_dir / XNU_IOKIT_CFLAGS
    require(iokit_cf.is_file(), f"missing {XNU_IOKIT_CFLAGS}")
    iokit_text = iokit_cf.read_text(errors="replace")
    require(
        f"-DIOASSERT={expected}" in iokit_text
        and f"-DIOASSERT={1 - expected}" not in iokit_text,
        f"{XNU_IOKIT_CFLAGS} has unexpected IOASSERT (expected {expected})",
    )
    bsd_cf = obj_dir / XNU_BSD_CFLAGS
    require(bsd_cf.is_file(), f"missing {XNU_BSD_CFLAGS}")
    bsd_text = bsd_cf.read_text(errors="replace")
    require(
        ("-DPROC_REF_DEBUG" in bsd_text) == bool(assertions),
        f"{XNU_BSD_CFLAGS} has unexpected PROC_REF_DEBUG (expected {bool(assertions)})",
    )
    (obj_dir / XNU_ASSERTION_STAMP).write_text(f"{expected}\n")
    return {
        "xnu_assertions": bool(assertions),
        "xnu_assertion_flags": {
            "mach_assert": expected,
            "ioassert": expected,
            "proc_ref_debug": bool(assertions),
        },
    }


def kernel(*, prepared=False, assertions=None):
    if not prepared:
        configure()
    check_adt()
    cpu = armcpu()
    gop = (
        scaled_gop()
        if os.environ.get("GK3_SCALE_VM") == "1" or os.environ.get("GK3_DEVICE") == "1"
        else None
    )
    series = Z / "patches/xnu/series"
    series_assertions = assertions_enabled_for_series(series)
    if assertions is None:
        assertions = series_assertions
    else:
        require(
            bool(assertions) == series_assertions,
            "XNU patch series disagrees with requested assertions mode",
        )
    xnu_build = T / "build/xnu"
    ios_obj = xnu_build / "ios-obj/DEVELOPMENT_ARM64_BCM2837"
    if sync_xnu_assertion_mode(xnu_build, assertions=assertions):
        print(
            f"[rebuild] switched XNU assertion mode to {'enabled' if assertions else 'disabled'}; "
            "purged cached DEVELOPMENT_ARM64_BCM2837 objects/headers for clean regeneration",
            flush=True,
        )
    purge_non_posix_xnu_version(ios_obj)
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
        *(["--local-module", f"kit:XnuPrelink={release.prelink()}"] if release.ACTIVE else []),
        *(["--local-module", f"driver:GopFramebuffer={gop}"] if gop else []),
        cwd=U,
        env=xnu_build_env(),
    )
    if gop:
        require(
            (T / "drivers/GopFramebuffer").resolve() == gop.resolve(),
            "wrong GOP checkout",
        )
    require(
        (T / "drivers/ArmCpu").resolve() == cpu.resolve(), "incorrect ArmCpu selected"
    )
    verify_xnu_assertion_artifacts(ios_obj, assertions=assertions)
    print(json.dumps(inspect_kernel(assertions=assertions), indent=2))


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


def adt_board(build, *, legacy=False):
    """Use UniXNU's typed string encoder. Historical packages lack the SoC label."""
    board = tomllib.loads((Z / "board.toml").read_text().replace(release.BETA, build))
    product = board["adt"]["product"]["string"]
    if legacy or build != release.BUILD:
        product.pop("product-soc-name")
    return board


def expect_board_soc(before, board):
    # Same /product key as UniXNU-caihong d573282, without rewriting packed
    # nodes, product model, serial, MIDR, frequency or the topology.
    name = board["adt"]["product"]["string"].get("product-soc-name")
    if name is not None:
        product = before["/device-tree/product"]
        require("product-soc-name" not in product, "unexpected SoC name in D30")
        require(board["board"]["soc"] == "sc8280xp" and 0 < len(name) <= 63
                and name.isascii() and name.isprintable(), "invalid SoC name")
        product["product-soc-name"] = name.encode("ascii") + b"\0"
    return name


def check_adt():
    sys.path.insert(0, str(U / "scripts"))
    from unixnu.devicetree import generate
    from unixnu.profiles import merge

    board = adt_board(BUILD)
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
    from paths import optional_d30_backup
    candidate = props(
        generate(dtb, merge(OS, board), unique_chip_id="1", trust=True, addon=True)
    )
    path = "/device-tree/chosen"
    d30_dir = optional_d30_backup()
    if d30_dir is not None:
        key = "EFI/UniXNU/Payloads/kernel-test.macho.adt"
        backup = d30_dir / key
        require(digest(backup) == HASH[key], "reference ADT mismatch")
        before = props(backup.read_bytes().replace(release.BASE_UUID, release.SYSTEM) if release.ACTIVE else backup.read_bytes())
        soc_name = expect_board_soc(before, board)
        for key in ["random-seed", "unique-chip-id"]:
            require(
                len(before[path][key]) == len(candidate[path][key]),
                "identity or seed width",
            )
            del before[path][key], candidate[path][key]
        require(
            before == candidate, "unexpected change to D30 ADT"
        )
    else:
        soc_name = board["adt"]["product"]["string"].get("product-soc-name")
        if soc_name is not None:
            require(
                candidate["/device-tree/product"].get("product-soc-name")
                == soc_name.encode("ascii") + b"\0",
                "missing or mismatched SoC name in ADT",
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
        "product_soc_name": soc_name,
        "match": "D30 plus declared SoC name, except unique-chip-id and random-seed; not a deployment ADT",
    }


def inspect_kernel(*, assertions=None):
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
    obj_dir = T / "build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837"
    if assertions is None:
        detected = detected_xnu_assertion_mode(obj_dir)
        assertions = (
            assertions_enabled_for_series(Z / "patches/xnu/series")
            if detected is None
            else (detected == "1")
        )
    assertion_meta = verify_xnu_assertion_artifacts(obj_dir, assertions=assertions)
    asm = (obj_dir / "osfmk/DEVELOPMENT/assym.s").read_text()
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
    require(
        has_posix_dev_kernel_version(KERNEL.read_bytes()),
        "XNU version string has non-POSIX build date (breaks ArmDTPlatform clock floor)",
    )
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
        **assertion_meta,
        "symbols": {n: symbols[n] for n in needed},
        "board_adt": check_adt(),
    }


if __name__ == "__main__":
    os.umask(0o077)
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("step", choices=["kernel", "loader", "inspect", "adt"])
    args = ap.parse_args()
    if args.step == "kernel":
        kernel()
    elif args.step == "loader":
        build_loader()
    elif args.step == "adt":
        print(check_adt())
    else:
        print(json.dumps(inspect_kernel(), indent=2))
