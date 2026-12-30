#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Build the isolated ADSP, SLPI, and/or NSP0 (CDSP0) preload entry. Does not change an ESP, menu or EFI pair."""
from __future__ import annotations

import argparse
from hashlib import sha256
import os
from pathlib import Path
import shutil
import struct
import subprocess as sp
import tempfile
import tomllib

from build_efi import archive, efi_pair, git, source
from paths import BUILD, ROOT, SOURCES_LOCK, firmware_file, upstream_root

ADSP_FW_BYTES = 12950508
SLPI_FW_BYTES = 6270976
NSP0_FW_BYTES = 3571712
ADSP_MEM_SIZE = 0x02000000
SLPI_MEM_SIZE = 0x01500000
NSP0_MEM_SIZE = 0x01E00000
MAX_METADATA_BYTES = 4 * 4096


def stage(root, qeb):
    pins = efi_pair.pins()
    adsp = tomllib.loads(SOURCES_LOCK.read_text())["adsp"]
    pin = adsp["stephan-gh/qebspil"]
    repo = source("qebspil", pin, [qeb])
    archive(repo, pin["commit"], root, "src", "COPYING")
    gnu = adsp["ncroxon/gnu-efi"]
    gitlink = sp.check_output(git(repo, "rev-parse", pin["commit"]+":external/gnu-efi"), text=True).strip()
    if gnu["commit"] != gitlink:
        raise ValueError("gnu-efi does not match qebspil")
    headers = source("gnu-efi", gnu, [repo/"external/gnu-efi", qeb.parent/"gnu-efi"])
    archive(headers, gnu["commit"], root, "inc")
    ux = pins["UniXNU/UniXNU"]
    unixnu = source("UniXNU", ux, [upstream_root()/"UniXNU-latest"])
    protocol = "package/UniXNUPkg/Include/Protocol/UniXNULoader.h"
    archive(unixnu, ux["commit"], root, protocol)
    (root/protocol).rename(root/"UniXNULoader.h")
    (root/"Uefi.h").write_text("#include <efi.h>\n")
    mu = pins["microsoft/mu_basecore"]
    edk = source("mu_basecore", mu, (BUILD/"gaokun3/feeds").glob("mu_basecore-*"))
    for suffix in ("elf_common.h", "elf32.h"):
        rel = "BaseTools/Source/C/GenFw/"+suffix
        archive(edk, mu["commit"], root, rel)
        (root/rel).rename(root/suffix)
    (root/"elf.h").write_text('#include "elf_common.h"\n#include "elf32.h"\n')
    (root/"string.h").write_text('#include <stddef.h>\nint strcmp(const char *, const char *);\n')
    # The authenticated firmware is already present in the selected EFI
    # image. Exclude only filesystem helpers and freeing of embedded data.
    fw = root/"src/fw.c"
    text = fw.read_text()
    fw.write_text(text[:text.index("static EFI_STATUS fw_read_file")] +
                  text[text.index("/* Used to upgrade"):text.index("void fw_free(")])
    pil = root/"src/pil.c"
    text = pil.read_text()
    pil.write_text(text[:text.index("void pil_free(")])


def check_pil_elf(
    blob: bytes,
    max_mem_size: int,
    max_metadata_bytes: int = MAX_METADATA_BYTES,
) -> dict[str, int]:
    """Validate an ELF32 Qualcomm PIL image against stephan-gh/qebspil fw.c invariants."""
    if len(blob) < 52:
        raise ValueError("PIL ELF truncated before ELF32 header")
    if blob[:4] != b"\x7fELF" or blob[4] != 1 or blob[5] != 1 or blob[6] != 1:
        raise ValueError("PIL image must be little-endian ELF32 v1")
    _, _, e_version, _, e_phoff, _, _, e_ehsize, e_phentsize, e_phnum = struct.unpack_from(
        "<HHIIIIIHHH", blob, 16
    )
    if e_version != 1 or e_ehsize != 52 or e_phentsize != 32 or (e_phoff & 3):
        raise ValueError("invalid PIL ELF32 header geometry")
    if e_phoff + e_phentsize * e_phnum > len(blob):
        raise ValueError("PIL ELF32 program header table out of bounds")

    meta_bytes = 0
    min_paddr = 0xFFFFFFFF
    max_paddr = 0
    load_segments = 0
    for idx in range(e_phnum):
        p_type, p_offset, _, p_paddr, p_filesz, p_memsz, _, _ = struct.unpack_from(
            "<IIIIIIII", blob, e_phoff + idx * e_phentsize
        )
        if p_paddr + p_memsz > 0xFFFFFFFF:
            raise ValueError(f"PIL ELF segment {idx} paddr+memsz overflows 32-bit address")
        if p_filesz > 0 and p_offset + p_filesz > len(blob):
            raise ValueError(f"PIL ELF segment {idx} file range out of bounds")
        if p_type == 0 and p_filesz > 0:
            meta_bytes += p_filesz
        elif p_type == 1:
            if p_filesz > p_memsz:
                raise ValueError(f"PIL ELF PT_LOAD segment {idx} filesz > memsz")
            load_segments += 1
            if p_paddr < min_paddr:
                min_paddr = p_paddr
            if p_paddr + p_memsz > max_paddr:
                max_paddr = p_paddr + p_memsz

    if meta_bytes == 0 or meta_bytes > max_metadata_bytes:
        raise ValueError(f"PIL ELF PT_NULL metadata {meta_bytes} B outside (0, {max_metadata_bytes}]")
    if load_segments == 0 or min_paddr > max_paddr:
        raise ValueError("PIL ELF missing PT_LOAD segments")
    load_span = max_paddr - min_paddr
    if load_span > max_mem_size:
        raise ValueError(
            f"PIL ELF PT_LOAD span {load_span:#x} exceeds carveout {max_mem_size:#x}"
        )
    return {
        "phnum": e_phnum,
        "load_segments": load_segments,
        "meta_bytes": meta_bytes,
        "min_paddr": min_paddr,
        "max_paddr": max_paddr,
        "load_span": load_span,
    }


def read_verified(path: Path, lock_key: str, expected_bytes: int, label: str, hint_name: str) -> bytes:
    expected = tomllib.loads(SOURCES_LOCK.read_text())[lock_key]["firmware"]
    if not path.is_file():
        raise SystemExit(f"Supply {hint_name} from {expected['source']}")
    blob = path.read_bytes()
    if len(blob) != expected_bytes or sha256(blob).hexdigest() != expected["sha256"]:
        raise ValueError(f"unexpected SC8280XP {label} firmware")
    return blob


def build(
    adsp_firmware: Path | None,
    slpi_firmware: Path | None,
    qeb: Path,
    output: Path | None = None,
    nsp0_firmware: Path | None = None,
) -> Path:
    if adsp_firmware is None and slpi_firmware is None and nsp0_firmware is None:
        raise ValueError("at least one of ADSP, SLPI, or NSP0 firmware must be selected")
    adsp_blob = (read_verified(adsp_firmware, "adsp", ADSP_FW_BYTES, "ADSP", "--firmware qcadsp8280.mbn")
                 if adsp_firmware is not None else None)
    slpi_blob = (read_verified(slpi_firmware, "slpi", SLPI_FW_BYTES, "SLPI", "--slpi-firmware qcslpi8280.mbn")
                 if slpi_firmware is not None else None)
    nsp0_blob = (read_verified(nsp0_firmware, "nsp0", NSP0_FW_BYTES, "NSP0", "--nsp0-firmware qccdsp8280.mbn")
                 if nsp0_firmware is not None else None)
    if adsp_blob is not None:
        check_pil_elf(adsp_blob, ADSP_MEM_SIZE)
    if slpi_blob is not None:
        check_pil_elf(slpi_blob, SLPI_MEM_SIZE)
    if nsp0_blob is not None:
        check_pil_elf(nsp0_blob, NSP0_MEM_SIZE)
    has_adsp = adsp_blob is not None
    has_slpi = slpi_blob is not None
    has_nsp0 = nsp0_blob is not None
    llvm = Path("/opt/homebrew/opt/llvm/bin/clang")
    cc = os.getenv("CLANG", str(llvm) if llvm.is_file() else "clang")
    ld = os.getenv("LLD_LINK", "lld-link")
    default_name = "AdspTrial.efi" if has_adsp else ("Nsp0Trial.efi" if has_nsp0 else "SlpiTrial.efi")
    dest_path = (output.expanduser().resolve() if output is not None else (BUILD/"efi/adsp"/default_name))
    dest_path.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=dest_path.parent) as tmp:
        obj = Path(tmp)
        stage(obj, qeb)
        asm = ['.section .rdata,"dr"\n']
        if adsp_blob is not None:
            (obj/"adsp.mbn").write_bytes(adsp_blob)
            asm.append(
                '.p2align 12\n.globl gAdspFirmware\ngAdspFirmware:\n'
                '.incbin "adsp.mbn"\n.globl gAdspFirmwareEnd\ngAdspFirmwareEnd:\n'
            )
        if slpi_blob is not None:
            (obj/"slpi.mbn").write_bytes(slpi_blob)
            asm.append(
                '.p2align 12\n.globl gSlpiFirmware\ngSlpiFirmware:\n'
                '.incbin "slpi.mbn"\n.globl gSlpiFirmwareEnd\ngSlpiFirmwareEnd:\n'
            )
        if nsp0_blob is not None:
            (obj/"nsp0.mbn").write_bytes(nsp0_blob)
            asm.append(
                '.p2align 12\n.globl gNsp0Firmware\ngNsp0Firmware:\n'
                '.incbin "nsp0.mbn"\n.globl gNsp0FirmwareEnd\ngNsp0FirmwareEnd:\n'
            )
        (obj/"firmware.S").write_text("".join(asm))
        target = "--target=aarch64-unknown-windows"
        flags = [target, "-ffreestanding", "-fno-stack-protector", "-fno-stack-check",
                 "-mno-stack-arg-probe", "-fshort-wchar", "-fno-builtin", "-O2", "-std=gnu11",
                 "-ffunction-sections", "-fdata-sections", "-I.", "-Iinc", "-Iinc/aarch64",
                 "-Iinc/protocol", "-Isrc", f"-I{ROOT/'efi/adsp'}",
                 f"-DGK_HAS_ADSP={1 if has_adsp else 0}",
                 f"-DGK_HAS_SLPI={1 if has_slpi else 0}",
                 f"-DGK_HAS_NSP0={1 if has_nsp0 else 0}",
                 "-Wall", "-Wextra", "-Werror", "-Wno-gnu-alignof-expression"]
        objects = []
        for name in ("scm", "external/cache", "event", "pil-types", "pil", "fw", "app"):
            src = ROOT/"efi/adsp/AdspTrial.c" if name == "app" else obj/f"src/{name}.c"
            objects.append(src.stem+".o")
            sp.run([cc, *flags, "-c", src, "-o", objects[-1]], check=True, cwd=obj)
        sp.run([cc, target, "-c", "firmware.S", "-o", "firmware.o"], check=True, cwd=obj)
        out = obj/dest_path.name
        sp.run([ld, "/subsystem:efi_application", "/nodefaultlib", "/entry:AdspEntry",
                "/filealign:512", "/base:0", "/opt:ref", "/timestamp:0", "/out:"+out.name,
                *objects, "firmware.o"], check=True, cwd=obj)
        image = out.read_bytes()
        pe = struct.unpack_from("<I", image, 0x3c)[0]
        rva, size = struct.unpack_from("<II", image, pe+24+112+5*8)
        adsp_marker = "gk-adsp-pre=".encode("utf-16-le")
        slpi_marker = "gk-slpi-pre=".encode("utf-16-le")
        nsp0_marker = "gk-nsp0-pre=".encode("utf-16-le")
        ok = (efi_pair.subsystem(image) == 10 and bool(rva) and bool(size)
              and (image.count(adsp_blob) == 1 if adsp_blob is not None else True)
              and (image.count(slpi_blob) == 1 if slpi_blob is not None else True)
              and (image.count(nsp0_blob) == 1 if nsp0_blob is not None else True)
              and ((adsp_marker in image) == has_adsp)
              and ((slpi_marker in image) == has_slpi)
              and ((nsp0_marker in image) == has_nsp0))
        if not ok:
            raise ValueError("invalid ARM64 EFI application, relocation table or DSP payload")
        out.replace(dest_path)
        shutil.copyfile(obj/"COPYING", dest_path.parent/"COPYING")
        print(sha256(image).hexdigest(), dest_path)
        return dest_path


if __name__ == "__main__":
    os.umask(0o077)
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("--firmware", type=Path, default=None,
                     help="SC8280XP ADSP firmware (qcadsp8280.mbn); default unless --slpi-only or --nsp0-only")
    cli.add_argument("--slpi-firmware", type=Path, default=None,
                     help="optional SC8280XP SLPI firmware (qcslpi8280.mbn) to preload alongside ADSP or with --slpi-only")
    cli.add_argument("--nsp0-firmware", type=Path, default=None,
                     help="optional SC8280XP NSP0/CDSP0 firmware (qccdsp8280.mbn, PAS 18) to preload alongside ADSP or with --nsp0-only")
    cli.add_argument("--slpi-only", action="store_true",
                     help="build a standalone SLPI-only preload app (SlpiTrial.efi) without ADSP or NSP0")
    cli.add_argument("--nsp0-only", action="store_true",
                     help="build a standalone NSP0-only preload app (Nsp0Trial.efi, PAS 18) without ADSP or SLPI")
    cli.add_argument("--output", type=Path, default=None,
                     help="optional output EFI application path")
    cli.add_argument("--qebspil", type=Path, default=upstream_root()/"qebspil")
    args = cli.parse_args()
    if args.slpi_only and args.nsp0_only:
        cli.error("--slpi-only and --nsp0-only are mutually exclusive")
    if args.slpi_only and (args.firmware is not None or args.nsp0_firmware is not None):
        cli.error("--slpi-only cannot be combined with --firmware or --nsp0-firmware")
    if args.nsp0_only and (args.firmware is not None or args.slpi_firmware is not None):
        cli.error("--nsp0-only cannot be combined with --firmware or --slpi-firmware")
    adsp_fw = None if (args.slpi_only or args.nsp0_only) else (args.firmware or firmware_file("qcadsp8280.mbn"))
    slpi_fw = args.slpi_firmware or (firmware_file("qcslpi8280.mbn") if args.slpi_only else None)
    nsp0_fw = args.nsp0_firmware or (firmware_file("qccdsp8280.mbn") if args.nsp0_only else None)
    build(adsp_fw, slpi_fw, args.qebspil, args.output, nsp0_firmware=nsp0_fw)
