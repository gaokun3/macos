"""Compile the opt-in internal USB MP host with this board's XNU compiler and verify the 26C5035r ABI."""

import json
import re

from d30 import HASH, KERNEL, digest, require
from device_abi import LLVM, object_symbols, object_vtable
from kernel_board import kernel_cpp
from rebuild import T
from stack import R, X, read


def header(dest):
    sheng = X / "src/UniXNU-sheng"
    rev = json.loads((R / "sources.json").read_text())["UniXNU/UniXNU-sheng"]

    def blob(name):
        return read("git", "-C", sheng, "show", f"{rev}:scripts/{name}")

    spec = json.loads(blob("usb-xhci-26C5035r.json"))
    require(
        spec["kernelcache_sha256"]
        == "d1003b5143ffd88439b4d45b6017f587171cfe6855660bed05370a2ea5db9fe9",
        "wrong xHCI kernel",
    )
    src = blob("build-gop-legacy-display-27.py")
    # Reuse sheng's exact IOService overrides. Tail method names, types and
    # clang ABI discriminators are specific to this macOS build.
    text = ["#pragma once", "#include <IOKit/IOService.h>"]
    for slot, macro in spec["macros"].items():
        text.append(f"#define {macro} {spec['methods'][slot]['name']}")
    a = src.index("class AppleUSBXHCI : public IOService {{")
    b = src.index("'''", a)
    text.append(
        src[a:b]
        .replace("{{", "{")
        .replace("{xhci_abi['instance_size']}", spec["instance_size"])
    )
    for i in range(spec["base_slots"], len(spec["slots"])):
        method = spec["methods"][str(i)]
        text.append(" virtual {returns} {name}({parameters});".format(**method))
    text.extend(
        ["};", f"static_assert(sizeof(AppleUSBXHCI)=={spec['instance_size']});"]
    )
    (dest / "OriginalUsbXhciABI.h").write_text("\n".join(text) + "\n")
    return spec


def verify(spec, obj):
    raw = obj.read_bytes()
    symbols = object_symbols(raw)
    slots = spec["slots"]
    entries = object_vtable(raw, symbols, "__ZTV15GaokunCoverHost", len(slots))
    require(len(slots) == 427 and all(entries), "missing xHCI method")
    prior = max((R / ".local/backups").glob("D30-Screen-*")) / KERNEL
    require(digest(prior) == HASH[KERNEL], "D30 mismatch")
    original = read(LLVM / "llvm-nm", "--defined-only", prior)
    addresses = {
        n: int(addr, 16)
        for addr, n in re.findall(r"^([a-f0-9]+) A (\S+)$", original, re.MULTILINE)
    }
    # D30 overrode these three methods directly. Check their original
    # Apple text symbols as well as the fixture targets and PAC tags.
    apple = {
        335: "__ZN12AppleUSBXHCI14createIOBufferEjy",
        418: "__ZN12AppleUSBXHCI9regRead32Eyj",
        420: "__ZN12AppleUSBXHCI10regWrite32Eyjj",
    }
    body = {
        n: int(addr, 16)
        for addr, n in re.findall(r"^([a-f0-9]+) [Tt] (\S+)$", original, re.MULTILINE)
    }
    slide = int(spec["collection_slide"], 16)
    result = {}
    for index, ((target, disc), (sym, word)) in enumerate(
        zip(slots, entries, strict=True)
    ):
        require(
            word >> 63
            and word >> 48 & 1
            and not (word >> 49 & 3)
            and (word >> 32) & 65535 == int(disc, 16),
            f"USB slot {index} signature {sym}",
        )
        if "12AppleUSBXHCI" in sym:
            addr = int(target, 16) + slide
            require(
                (
                    body.get(apple[index])
                    if index in apple
                    else addresses.get(sym + ".original")
                )
                == addr,
                f"USB slot {index} source mismatch {sym}",
            )
            result[sym] = addr
        elif index >= spec["base_slots"]:
            require(
                "GaokunCoverHost" in sym and str(index) in spec["macros"],
                f"USB slot {index}: unexpected override",
            )
    for sym, addr in spec["bindings"].items():
        name = (
            sym
            if sym.startswith("__ZTV") or sym.endswith("gMetaClassE")
            else sym + ".original"
        )
        require(addresses.get(name) == int(addr, 16) + slide, f"USB import {sym}")
        result[sym] = addresses[name]
    for sym, _, kind in symbols:
        if kind == 1 and "12AppleUSBXHCI" in sym:
            require(sym in result, "Unverified xHCI method " + sym)
    return result


def prepare(out):
    out.mkdir(parents=True, exist_ok=True)
    spec = header(out)
    obj = out / "GaokunCover.o"
    kernel_cpp(
        T,
        R / "board/gaokun3/native/GaokunCover.cpp",
        obj,
        ["-I" + str(out), "-mgeneral-regs-only", "-Wframe-larger-than=4096"],
    )
    links = verify(spec, obj)
    print("USB MP verified", len(spec["slots"]), "slots,", len(links), "imports")
    return obj, links


if __name__ == "__main__":
    prepare(X / "native/cover")
