"""Read-only QEMU storage build. No access to disks, physical or attached."""

import json
import os
import re
import shutil
import sys
import tempfile
from pathlib import Path

from d30 import HASH, digest, require
from stack import R, X, read, run

BASE = X / "src/Gaokun3-UniXNU"
UP = BASE / "UniXNU-gaokun3/drivers/GaokunR3Support"
SRC = R / "board/gaokun3/storage"
LLVM = Path("/opt/homebrew/opt/llvm/bin")
D = X / "gaokun3/storage"


def cut(s, a, b, insert=""):
    start = s.index(a)
    end = s.index(b, start)
    return s[:start] + insert + s[end:]


def headers(out):
    pin = json.loads((R / "sources.json").read_text())["grayawa/Gaokun3-UniXNU"]
    require(read("git", "-C", BASE, "rev-parse", "HEAD") == pin, "wrong NVMe driver")

    def source(name):
        return (
            read("git", "-C", BASE, "show", pin + ":" + str((UP / name).relative_to(BASE))) + "\n"
        )

    h = source("GaokunNvme.h")
    # Retain the original identify, admin, polled read and batch read logic.
    h = cut(h, "inline uint64_t dataPages", "// Each DMA object")
    h = cut(
        h,
        "        if (io && opcode != 2)",
        "        auto *data = pages + 2048;",
        '        if (io && opcode != 2) return "read-only";\n',
    )
    h = cut(h, "    const char *writeData(", "    const char *read(")
    h = h[: h.index("template <typename Bus>\nconst char *readController")] + "}\n"
    # QEMU firmware can leave the controller disabled after ExitBootServices.
    h = cut(
        h,
        "    bus.write(0x14, r.cc |",
        "    const unsigned bytesToClear",
        """    if (r.cc & 1) {
        bus.write(0x14, r.cc | (1U << 14));
        if (!waitStatus(12, 8, 5000)) return "fw-shutdown";
        bus.write(0x14, 0);
        if (!waitStatus(1, 0, timeout)) return "fw-disable";
    }
""",
    )
    h = h.replace(
        'return !io ? "queue-error" : opcode == 2 ? "read-error" : opcode ? "write-error" : "flush-error";',
        'return io ? "read-error" : "queue-error";',
    )
    block = source("GaokunNvmeBlock.h").replace(
        '#include "GaokunNvmeData.h"', '#include "GaokunNvme.h"'
    )
    block = cut(block, "        void *raw;", "    };")
    block = cut(block, "    // RamBlock owns", "    template <typename Bus>")
    block = cut(block, "            if (!req->buffer)", "            __atomic_add_fetch(&requests")
    block = block.replace(", nullptr, GaokunNvme::DataOp::Read, false, false", "")
    block = block.replace("    thread_t worker = THREAD_NULL;", "").replace(
        "        worker = current_thread();", ""
    )
    if os.environ.get("GK3_VERIFIED_VM") == "1":
        block = cut(
            block,
            "                const bool batch",
            "                offset += length;",
            """
                unsigned n=8-(req->block&7);
                if (n>req->count) n=unsigned(req->count);
                failure=GkVerified::copy(q,req->buffer,offset,req->block,n);
                if(failure)break;
                const unsigned length=n*sector;
""",
        )
    gpt = source("GaokunNvmeGpt.h")
    gpt = cut(gpt, "// B720D5DB", "template <typename Bus>")
    gpt = cut(
        gpt, "            if (r.isolated && unixnuType", "            if (r.partitions < kMaxParts)"
    )
    gpt = gpt.replace("    unsigned rootSlot = 0;", "")
    gpt = cut(gpt, "    if (r.isolated)", "    if (r.arrayOk && r.protective")
    # Match the entire APFS partition type, not just its low 32 bits.
    gpt = gpt.replace(
        "r.typeId[r.partitions] = data[j];",
        """r.typeId[r.partitions] =
                wordPair(data+j)==0x11aa00007c3457efULL &&
                wordPair(data+j+2)==0xacec4365300011aaULL ? data[j] : 0;""",
    )
    for filename, text in [
        ("GaokunNvme.h", h),
        ("GaokunNvmeGpt.h", gpt),
        ("GaokunNvmeBlock.h", block),
    ]:
        require(
            not any(
                t in text
                for t in ("writeData(", "flushData(", "DataOp", "transferData(", "bool store(")
            ),
            filename,
        )
        (out / filename).write_text(text)


def bindings(tree, out, obj, provider=None):
    ref = "EFI/UniXNU/Payloads/kernel-test.macho"
    original = max((R / ".local/backups").glob("D30-Screen-*")) / ref
    require(digest(original) == HASH[ref], "D30 changed")
    candidate = D / "baseline/kernel.macho"
    nm = LLVM / "llvm-nm"
    prior = read(nm, "--defined-only", original)
    current = read(nm, "--defined-only", candidate)
    symbols = {
        n: int(v, 16) for v, n in re.findall(r"^([a-f0-9]+) [TS] (\S+)$", current, re.MULTILINE)
    }
    stubs = []
    addresses = []
    imports = {x for x in read(nm, "-u", "-j", obj).split() if "IOBlockStorageDevice" in x}
    if provider is not None:
        accel = {x for x in read(nm, "-u", "-j", provider).split() if "IOAccelerator" in x}
        require(
            accel
            == {
                "__ZN13IOAccelerator10gMetaClassE",
                "__ZN13IOAcceleratorC2EPK11OSMetaClass",
                "__ZN13IOAcceleratorD2Ev",
            },
            "unexpected accelerator ABI",
        )
        imports.update(accel)
    for name in sorted(imports):
        data = name.endswith("10gMetaClassE") or name.startswith("__ZTV")
        target = name if data else name + ".original"
        m = re.search(r"^([a-f0-9]+) A " + re.escape(target) + "$", prior, re.MULTILINE)
        require(m and int(m[1], 16) == symbols.get(name), "missing matching kernel ABI " + name)
        require(not re.search(r"DeviceD[01]Ev$", name), "abstract destructor")
        addresses.append(f".globl {target}\n.set {target}, 0x{m[1]}\n")
        if not data:
            stubs.append(f".globl {name}\n{name}:\n  bti c\n  b {target}\n")
    asm = out / "StorageABI.S"
    asm.write_text(".text\n.p2align 2\n" + "".join(stubs))
    (out / "StorageAddresses.S").write_text("".join(addresses))
    for name in ("StorageABI", "StorageAddresses"):
        run(
            "xcrun",
            "clang",
            "-target",
            "arm64e-apple-ios27.0",
            "-isysroot",
            read("xcrun", "--sdk", "iphoneos", "--show-sdk-path"),
            "-c",
            out / (name + ".S"),
            "-o",
            out / (name + ".o"),
        )


def build(tree, out, kernel_cpp):
    headers(out)
    flags, more = ["-DGK3_VERIFIED_VM=0"], []
    if os.environ.get("GK3_VERIFIED_VM") == "1":
        import volume_policy

        flags, more = volume_policy.compile_policy(tree, out, kernel_cpp)
    if os.environ.get("GK3_DATA_VM") == "1":
        import vm_data

        flags.append("-DGK3_DATA_VM=1")
        more.append(vm_data.build(tree, out, kernel_cpp))
    obj = out / "GaokunNvme.o"
    kernel_cpp(
        tree,
        SRC / "GaokunNvme.cpp",
        obj,
        [
            *flags,
            "-I" + str(out),
            "-I" + str(tree / "build/storage-abi/include"),
            "-mgeneral-regs-only",
            "-Wframe-larger-than=4096",
        ],
    )
    late = out / "GaokunNvme.late.o"
    run(
        LLVM / "llvm-objcopy",
        "--remove-section=__DATA,__mod_init_func",
        "--globalize-symbol=__GLOBAL__sub_I_GaokunNvme.cpp",
        obj,
        late,
    )
    provider = None
    if os.environ.get("GK3_CPU_METAL") == "1":
        from stack import M

        obj = out / "GaokunCpuMetal.o"
        kernel_cpp(
            tree,
            SRC.parent / "package/GaokunCpuMetal.cpp",
            obj,
            ["-I" + str(M), "-mgeneral-regs-only"],
        )
        provider = out / "GaokunCpuMetal.late.o"
        run(
            LLVM / "llvm-objcopy",
            "--remove-section=__DATA,__mod_init_func",
            "--globalize-symbol=__GLOBAL__sub_I_GaokunCpuMetal.cpp",
            obj,
            provider,
        )
        more.append(provider)
    bindings(tree, out, late, provider)
    return [late, out / "StorageABI.o", out / "StorageAddresses.o", *more]


def experiment():
    import rebuild

    scale = sys.argv[1:] == ["metal-scale"]
    os.environ["GK3_SCALE_VM"] = "1" if scale else "0"
    jit = scale or sys.argv[1:] == ["metal-render"]
    clock = jit or sys.argv[1:] == ["metal-clock"]
    os.environ["GK3_CLOCK_VM"] = "1" if clock else "0"
    metal = clock or sys.argv[1:] == ["metal"]
    if metal:
        from stack import ensure_source

        name = "UniXNU/AdrenoMetal"
        ensure_source(name, json.loads((R / "sources.json").read_text())[name])
    os.environ["GK3_CPU_METAL"] = "1" if metal else "0"
    public = metal or sys.argv[1:] == ["public"]
    data = public or sys.argv[1:] == ["data"]
    wide = data or sys.argv[1:] == ["cache-va"]
    os.environ["GK3_DATA_VM"] = "1" if data else "0"
    cache = wide or sys.argv[1:] == ["cache"]
    if wide:
        # Keep the original patch list reproducible for the 39/39 control.
        stage = X / "gaokun3-va"
        shutil.copytree(
            rebuild.Z, stage, dirs_exist_ok=True, ignore=shutil.ignore_patterns(".cache")
        )
        with (stage / "patches/xnu/series").open("a") as f:
            f.write("user-va47.patch\n")
            if metal:
                f.write("cpu-metal-observe.patch\n")
            if jit:
                f.write("renderer-vm.patch\n")
            if public:
                from stack import ensure_source

                name = "DevEslam1/UniXNU-pipa-macos27"
                pin = json.loads((R / "sources.json").read_text())[name]
                ensure_source(name, pin)
                patch = "05-macos-lockdown-mode-state-public.patch"
                upstream = X / "src/UniXNU-pipa-macos27"
                (stage / "patches/xnu" / patch).write_text(
                    read("git", "-C", upstream, "show", pin + ":patches/xnu-12377/" + patch) + "\n"
                )
                f.write(patch + "\n")
        if data:
            import vm_data

            vm_data.seed_info()
            cfg = stage / "configs/gaokun3_macos_defconfig"
            cfg.write_text(
                cfg.read_text().replace(
                    "CONFIG_XNU_NATIVE_RAM_BLOCK=n", "CONFIG_XNU_NATIVE_RAM_BLOCK=y"
                )
            )
            os.environ.update(
                XNU_OWNER_BOOT_MANIFEST="1",
                XNU_OWNER_DATA_MOUNT="1",
                XNU_OWNER_DATA_VOLUME_UUID=vm_data.UUID,
            )
        rebuild.Z = stage
        os.environ["GK3_USER_VA47"] = "1"
    verified = cache or sys.argv[1:] == ["verified"]
    dest = (
        D / "metal-scale"
        if scale
        else D / "metal-render"
        if jit
        else D / "metal-clock"
        if clock
        else D / "metal"
        if metal
        else D / "public"
        if public
        else D / "data"
        if data
        else D / "cache-va"
        if wide
        else D / "cache"
        if cache
        else D / "verified"
        if verified
        else D
    )
    os.environ["GK3_SYSTEMOS_VM"] = "1" if cache else "0"
    if cache:
        rebuild.hvf_loader(cache=True)
        os.environ.update(
            XNU_OWNER_CACHE_MOUNT="1", XNU_OWNER_CACHE_STARTUP="1", XNU_OWNER_UNION_SYSTEMOS="1"
        )
    dest.mkdir(parents=True, exist_ok=True)
    if verified:
        os.environ.update(
            GK3_VERIFIED_VM="1",
            XNU_SOURCE_STORAGE="1",
            XNU_OWNER_ROOT_AUDIT="1",
            XNU_OWNER_ROOT_TRUST="1",
        )
    else:
        os.environ["GK3_VERIFIED_VM"] = "0"
    saved = D / "baseline"
    active = rebuild.KERNEL.parent
    require(not saved.exists(), "storage build in progress or preserved baseline exists")
    info = rebuild.inspect_kernel()
    active.rename(saved)
    try:
        os.environ["GK3_STORAGE_VM"] = "1"
        rebuild.kernel()
        image = active / "kernel.macho"
        symbols = read(LLVM / "llvm-nm", "--defined-only", image)
        require(
            " _gaokun_nvme_probe" in symbols and " _gk_storage_verified" in symbols,
            "missing VM driver",
        )
        require((" _gaokun_clock_interface_probe" in symbols) == clock, "wrong clock variant")
        require((" _gaokun_cpu_metal_probe" in symbols) == metal, "wrong accelerator variant")
        if data:
            require(
                ("_sysctl__security_mac_lockdown_mode_state_public" in symbols) == public,
                "unexpected public interface",
            )
            require(
                " _native_ram_block_ready" in symbols and " _native_owner_data_stage" in symbols,
                "missing VM Data entry",
            )
        if verified:
            require(
                " _native_verified_block_root_authorized" in symbols
                and " _native_owner_root_apple_autherr" in symbols,
                "verified root flags missing",
            )
        for file in ("kernel.macho", "kernel.json", "kernel.map.json"):
            (active / file).replace(dest / file)
    finally:
        if active.exists():
            with tempfile.TemporaryDirectory(dir=D) as tmp:
                active.rename(Path(tmp) / "scratch")
        saved.rename(active)
    require(digest(rebuild.KERNEL) == info["sha256"], "baseline changed")
    print("Isolated storage kernel", digest(dest / "kernel.macho"))


if __name__ == "__main__":
    os.umask(0o077)
    experiment()
