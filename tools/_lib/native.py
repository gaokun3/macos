"""Build the isolated single-queue A690 object library against Apple's Kernel SDK headers."""

import os
import shutil
import tempfile
from pathlib import Path

import platform_a690 as a690
from stack import R, X, read, run


def patch(dest):
    shutil.copytree(X / "src/Adreno740", dest, ignore=shutil.ignore_patterns(".git"))
    run("git", "apply", "--no-index", R / "gpu/native/a690-ring.patch", cwd=dest)
    # Select the pinned A6xx CP_ME_INIT path with the native single-queue ring.
    for ext in (".h", ".cpp"):
        name = "NativeAdrenoCpInit" + ext
        shutil.copyfile(X / "src/Adreno650" / name, dest / name)
    cp_init = dest / "NativeAdrenoCpInit.cpp"
    src = cp_init.read_text()
    old_enum = "    CpInitWords = 10,\n    CpA6xxMeInitWords = 8"
    new_enum = (
        "    CpInitWords = 11,\n"
        "    CpA6xxMeInitWords = 8,\n"
        "    CpA6xxPwrupMeInitWords = 10"
    )
    if old_enum not in src:
        raise ValueError("NativeAdrenoCpInit enum anchor changed")
    src = src.replace(old_enum, new_enum, 1)
    old_a6xx = (
        "    if(a6xx) {\n"
        "        /* a6xx_cp_init: mask 0x2f (multiple hardware contexts, error detection, ...), 3 hardware contexts, 0x20000000 no\n"
        "         * header dump, then zeros (no workarounds, padding). */\n"
        "        if(AdrenoPM4Type7(CpMeInitOpcode,CpA6xxMeInitWords,&words[0])!=AdrenoPM4Success)return poison();\n"
        "        words[1]=0x2f;words[2]=0x00000003;words[3]=0x20000000;\n"
        "        uint32_t value=0;\n"
        "        if(ring->submit(words,1+CpA6xxMeInitWords,&value))return poison();\n"
        "        done_=true;*fence=value;\n"
        "        return kIOReturnSuccess;\n"
        "    }"
    )
    new_a6xx = (
        "    if(a6xx) {\n"
        "        uint32_t value=0;\n"
        "        if(config->pwrup_reglist_iova) {\n"
        "            /* a6xx_cp_init with IFPC/preemption pwrup_reglist (gaokun3-linux a6xx_gpu.c:971-988):\n"
        "             * 11 dwords total (OUT_PKT7(CP_ME_INIT, 10)), mask 0x16f, op_mode=2, iova, trailing 0. */\n"
        "            if(AdrenoPM4Type7(CpMeInitOpcode,CpA6xxPwrupMeInitWords,&words[0])!=AdrenoPM4Success)return poison();\n"
        "            words[1]=0x0000016fu;words[2]=0x00000003u;words[3]=0x20000000u;\n"
        "            words[4]=0u;words[5]=0u;words[6]=0u;words[7]=0x00000002u;\n"
        "            words[8]=(uint32_t)config->pwrup_reglist_iova;\n"
        "            words[9]=(uint32_t)(config->pwrup_reglist_iova>>32);\n"
        "            words[10]=0u;\n"
        "            if(ring->submit(words,1+CpA6xxPwrupMeInitWords,&value))return poison();\n"
        "        } else {\n"
        "            /* a6xx_cp_init: mask 0x2f (multiple hardware contexts, error detection, ...), 3 hardware contexts, 0x20000000 no\n"
        "             * header dump, then zeros (no workarounds, padding). */\n"
        "            if(AdrenoPM4Type7(CpMeInitOpcode,CpA6xxMeInitWords,&words[0])!=AdrenoPM4Success)return poison();\n"
        "            words[1]=0x2f;words[2]=0x00000003;words[3]=0x20000000;\n"
        "            if(ring->submit(words,1+CpA6xxMeInitWords,&value))return poison();\n"
        "        }\n"
        "        done_=true;*fence=value;\n"
        "        return kIOReturnSuccess;\n"
        "    }"
    )
    if old_a6xx not in src:
        raise ValueError("NativeAdrenoCpInit a6xx anchor changed")
    cp_init.write_text(src.replace(old_a6xx, new_a6xx, 1))


def cp_includes(work):
    a690.port(work)
    return ["-I" + str(p) for p in (work, a690.GPU, a690.KIT, a690.MMU, a690.QCOM)]


def build():
    os.umask(0o077)
    sdk = Path(read("xcrun", "--sdk", "macosx", "--show-sdk-path"))
    headers = sdk / "System/Library/Frameworks/Kernel.framework/Headers"
    pm4 = X / "kits/AdrenoPM4"
    dest = X / "build/arm64e"
    dest.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=X) as work:
        kit = Path(work) / "Adreno690"
        patch(kit)
        args = [
            "-target",
            "arm64e-apple-macos27.0",
            "-isysroot",
            sdk,
            "-O2",
            "-ffreestanding",
            "-mgeneral-regs-only",
            "-fstack-protector-strong",
            "-DKERNEL",
            "-DKERNEL_EXTENSION",
            "-I",
            kit,
            "-I",
            pm4,
            *cp_includes(Path(work)),
            "-isystem",
            headers,
            "-Wall",
            "-Werror",
            "-Wno-unused-parameter",
            "-fno-common",
        ]
        objects = []
        for src in [
            pm4 / "AdrenoPM4.c",
            kit / "NativeAdrenoRing.cpp",
            kit / "NativeAdrenoPreempt.cpp",
            kit / "NativeAdrenoCpInit.cpp",
            a690.GPU / "GaokunCp.cpp",
            a690.GPU / "GaokunGx.cpp",
            a690.GPU / "GaokunLaunch.cpp",
        ]:
            extra = (
                ["-std=c++23", "-fno-rtti", "-fno-exceptions", "-fapple-kext"]
                if src.suffix == ".cpp"
                else ["-std=c11"]
            )
            obj = Path(work) / (src.stem + ".o")
            run("xcrun", "clang", *args, *extra, "-c", src, "-o", obj)
            objects.append(obj)
        archive = Path(work) / "libGaokunA690Ring.a"
        run("/opt/homebrew/opt/llvm/bin/llvm-ar", "--format=darwin", "rcsD", archive, *objects)
        if read("lipo", "-archs", archive) != "arm64e":
            raise ValueError("architecture")
        archive.replace(dest / archive.name)
        print("PASS arm64e ring, A6xx CP init and scratch submit. No hardware activation.")


if __name__ == "__main__":
    build()
