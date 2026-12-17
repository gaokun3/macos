"""Generate the physical storage and CPU renderer bindings from the pinned D30 fileset."""

import re
from pathlib import Path

from d30 import HASH, digest, require
from stack import R, read, run

LLVM = Path("/opt/homebrew/opt/llvm/bin")


def bindings(out, obj, provider, candidate=None):
    ref = "EFI/UniXNU/Payloads/kernel-test.macho"
    original = max((R / ".local/backups").glob("D30-Screen-*")) / ref
    require(digest(original) == HASH[ref], "D30 changed")

    nm = LLVM / "llvm-nm"
    prior = read(nm, "--defined-only", original)
    current = prior if candidate is None else read(nm, "--defined-only", candidate)
    symbols = {
        n: int(v, 16)
        for v, n in re.findall(r"^([a-f0-9]+) [TS] (\S+)$", current, re.MULTILINE)
    }
    stubs = []
    addresses = []
    imports = {
        x for x in read(nm, "-u", "-j", obj).split() if "IOBlockStorageDevice" in x
    }
    if provider is not None:
        accel = {
            x for x in read(nm, "-u", "-j", provider).split() if "IOAccelerator" in x
        }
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
        require(
            m and int(m[1], 16) == symbols.get(name),
            "missing matching kernel ABI " + name,
        )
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
