"""Compile the opt-in internal USB MP host with this board's XNU compiler and verify the 26C5035r ABI."""

import hashlib
import json
import re
import struct

from d30 import HASH, KERNEL, digest, require
from device_abi import LLVM, macho, object_symbols, object_vtable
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


# Declarations from Kernel.framework/Headers/IOKit/usb. Every direct
# import is resolved once against D30 and again against the final fileset.
PIPE_IMPORTS = {
    "__ZN18IOUSBHostInterface13deviceRequestERN11StandardUSB13DeviceRequestEPvRjj",
    "__ZN18IOUSBHostInterface8copyPipeEh",
    "__ZN13IOUSBHostPipe2ioEP18IOMemoryDescriptorjRjj",
    "__ZN13IOUSBHostPipe5abortEjiP9IOService",
}


def pipe_symbols(native, symbols):
    used = {n for n in native if "IOUSBHost" in n}
    require(
        used == PIPE_IMPORTS and used <= symbols.keys(), "unverified USB pipe import"
    )
    return {name: symbols[name] for name in used}


def verify_final(data, nm, links):
    # The Apple classes live in the input collection. Some imported xHCI
    # names are opaque ABI labels. Check the actual signed vtable words.
    spec = json.loads(
        (X / "src/UniXNU-sheng/scripts/usb-xhci-26C5035r.json").read_text()
    )
    hid = json.loads(
        (X / "src/UniXNU-sheng/scripts/hid-device-26C5035r.json").read_text()
    )
    symbols = {
        n: int(a, 16)
        for a, n in re.findall(r"^([a-f0-9]+) [STst] (\S+)$", nm, re.MULTILINE)
    }
    segs = [
        struct.unpack_from("<4Q", data, off + 24)
        for c, off, _ in macho(data)["commands"]
        if c == 25
    ]
    base = min(x for x, _, _, n in segs if n)
    if "_gaokun_cover_input_stats" in symbols:
        # UniXNU-sheng d2e65cc1 KeyboardCover.cpp, NATIVE_COVER_POINTER.
        # Check the descriptor in the final fileset, not just the generator.
        va = symbols["__ZL20smartCoverDescriptor"]
        offset = next(
            z + va - x for x, _, z, size in segs if x <= va and va + 179 <= x + size
        )
        blob = data[offset : offset + 179]
        require(
            hashlib.sha256(blob).hexdigest()
            == "a29de8720b37aeacefa20f5874c10dabbc916145607be222f85a538feb00fefe"
            and b"\x09\x66" not in blob
            and "_wn8030_pointer_report_at" in symbols
            and "_native_keyboard_census" not in symbols,
            "unexpected keyboard/mouse descriptor or raw touch diagnostics",
        )
        print(
            "Verified macOS cover keyboard and relative mouse, no Keyboard Power collection"
        )

    def table(name, slots):
        va = symbols["__ZTV" + name] + 16
        for x, _, z, size in segs:
            if x <= va and va + 8 * len(slots) <= x + size:
                break
        else:
            raise RuntimeError("unmapped vtable " + name)
        words = struct.unpack_from(f"<{len(slots)}Q", data, z + va - x)
        for i, (w, (_, disc)) in enumerate(zip(words, slots, strict=True)):
            require(
                (w >> 63) and ((w >> 32) & 65535) == int(disc, 16),
                f"{name} PAC slot {i}",
            )
        return [base + (w & 0x3FFFFFFF) for w in words]

    xhci = table("12AppleUSBXHCI", spec["slots"])
    usb = table("18IOUSBHostHIDDevice", hid["slots"])
    raw = table("11IOHIDDevice", hid["slots"])
    for call in ("9getReport", "9setReport"):
        suffix = call + "EP18IOMemoryDescriptor15IOHIDReportTypej"
        index = raw.index(symbols["__ZN11IOHIDDevice" + suffix])
        require(
            usb[index] == symbols["__ZN18IOUSBHostHIDDevice" + suffix],
            "USB HID method mismatch",
        )
    slide = int(spec["collection_slide"], 16)
    require(len(xhci) == 427 and len(usb) == 334, "bad USB ABI")
    require(len(links) == 180, "incomplete xHCI binding table")
    for sym, addr in links.items():
        if sym in spec["bindings"]:
            require(
                symbols.get(sym) == addr == int(spec["bindings"][sym], 16) + slide,
                "xHCI symbol " + sym,
            )
        else:
            require(
                any(
                    xhci[i] == addr == int(slot[0], 16) + slide
                    for i, slot in enumerate(spec["slots"])
                ),
                "xHCI target " + sym,
            )
    print("Verified AppleUSBXHCI 427 slots and IOUSBHostHIDDevice 334 inherited slots")


def prepare(out):
    out.mkdir(parents=True, exist_ok=True)
    spec = header(out)
    obj = out / "GaokunCover.o"
    kernel_cpp(
        T,
        R / "board/gaokun3/native/GaokunCover.cpp",
        obj,
        [
            "-I" + str(out),
            "-DGK3_USB_HOST=1",
            "-mgeneral-regs-only",
            "-Wframe-larger-than=4096",
        ],
    )
    links = verify(spec, obj)
    print("USB MP verified", len(spec["slots"]), "slots,", len(links), "imports")
    return obj, links


if __name__ == "__main__":
    out = X / "native/cover"
    _, links = prepare(out)
    dest = X / "native" / (X / "native/candidate").read_text().strip()
    kernel = dest / "kernel.macho"
    require(kernel.is_file() and digest(kernel) == dest.name, "invalid candidate")
    nm = read(LLVM / "llvm-nm", "--defined-only", kernel)
    verify_final(kernel.read_bytes(), nm, links)
    if "_gaokun_cover_start" in nm:
        from device_package import abi

        abi(dest)
        table = {
            n.removesuffix(".original"): int(v, 16)
            for n, v in re.findall(
                r"^\.set (\S+), 0x([0-9a-f]+)$",
                (dest / "StorageAddresses.S").read_text(),
                re.MULTILINE,
            )
        }
        require(
            all(table.get(n) == addr for n, addr in links.items()),
            "candidate host import mismatch",
        )
        print(
            "Checked 180 named host bindings and 4 direct interface/pipe methods against 26C5035r"
        )
