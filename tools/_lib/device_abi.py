"""Generate the physical storage and CPU renderer bindings from the pinned D30 fileset."""

import release_apfs as release_os
import json
import re
import struct
from pathlib import Path

from d30 import HASH, digest, require
from paths import kernel_src_pins, optional_d30_backup
from stack import R, X, read, run

LLVM = Path("/opt/homebrew/opt/llvm/bin")


def bindings(
    out, obj, provider, candidate=None, *, hid=None, board_hid=None, cover=None
):
    nm = LLVM / "llvm-nm"
    if release_os.ACTIVE:
        prior = ""
        symbols = release_os.symbols()
    else:
        ref = "EFI/UniXNU/Payloads/kernel-test.macho"
        d30 = optional_d30_backup()
        require(d30 is not None, "legacy non-26C62 build requires a D30-Screen backup")
        original = d30 / ref
        require(digest(original) == HASH[ref], "D30 changed")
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
    if hid is not None:
        verify_hid(hid, prior)
        imports.update(
            x for x in read(nm, "-u", "-j", hid).split() if "IOHIDDevice" in x
        )
    if board_hid:
        import cover_abi

        verify_hid(out / "GaokunBoardHid.o", prior, "__ZTV14GaokunBoardHid")
        verify_hid(out / "GaokunBoardHid.o", prior, "__ZTV14GaokunTrackpad")
        native = set(read(nm, "-u", "-j", board_hid).split())
        imports.update(x for x in native if "11IOHIDDevice" in x)
        cover.update(cover_abi.pipe_symbols(native, symbols))
        imports.update(cover)
    for name in sorted(imports):
        data = name.endswith("10gMetaClassE") or name.startswith("__ZTV")
        target = name if data else name + ".original"
        m = re.search(r"^([a-f0-9]+) A " + re.escape(target) + "$", prior, re.MULTILINE)
        if cover and name in cover:
            address = cover[name]
        elif release_os.ACTIVE:
            require(name in symbols, "missing release ABI " + name)
            address = symbols[name]
        else:
            require(
                m and int(m[1], 16) == symbols.get(name),
                "missing matching kernel ABI " + name,
            )
            address = int(m[1], 16)
        require(not re.search(r"DeviceD[01]Ev$", name), "abstract destructor")
        addresses.append(f".globl {target}\n.set {target}, 0x{address:x}\n")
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


# Object parsers adapted from UniXNU-sheng build-gop-legacy-display-27.py.
def macho(data):
    """Load commands, segments and sections of an arm64e relocatable object."""
    magic, cpu, _, _, count = struct.unpack_from("<5I", data)
    require(magic == 0xFEEDFACF and cpu == 0x100000C, "arm64 Mach-O object")
    commands, segments, offset = [], [], 32
    for _ in range(count):
        command, size = struct.unpack_from("<2I", data, offset)
        commands.append((command, offset, size))
        if command == 0x19:
            nsects = struct.unpack_from("<I", data, offset + 64)[0]
            sections = []
            for i in range(nsects):
                at = offset + 72 + 80 * i
                va, length, fileoff = struct.unpack_from("<QQI", data, at + 32)
                sections.append(
                    {
                        "name": data[at : at + 16].rstrip(b"\0").decode(),
                        "va": va,
                        "size": length,
                        "fileoff": fileoff,
                        "command_offset": at,
                    }
                )
            segments.append({"sections": sections})
        offset += size
    return {"commands": commands, "segments": segments}


def object_symbols(data):
    commands = macho(data)["commands"]
    st = next(p for c, p, _ in commands if c == 2)
    sy, count, strings, _ = struct.unpack_from("<4I", data, st + 8)
    found = []
    for i in range(count):
        ix, kind, _, _, va = struct.unpack_from("<IBBHQ", data, sy + i * 16)
        found.append(
            (data[strings + ix : data.index(b"\0", strings + ix)].decode(), va, kind)
        )
    return found


def object_vtable(data, found, name, count):
    """[(symbol, signed word)] of the first count entries of vtable name (authenticated pointer relocations)."""
    va = next(v for n, v, _ in found if n == name)
    entries = {}
    for segment in macho(data)["segments"]:
        for sec in segment["sections"]:
            if sec["va"] <= va < sec["va"] + sec["size"]:
                ro, rc = struct.unpack_from("<2I", data, sec["command_offset"] + 56)
                for i in range(rc):
                    offset, bits = struct.unpack_from("<2I", data, ro + i * 8)
                    if bits >> 27 & 1 and bits >> 25 & 3 == 3 and bits >> 28 == 11:
                        entries[sec["va"] + offset] = (
                            found[bits & 0xFFFFFF][0],
                            struct.unpack_from("<Q", data, sec["fileoff"] + offset)[0],
                        )
    return [entries.get(va + 16 + i * 8) for i in range(count)]


def make_transport(out):
    src = X / "src/Gaokun3-UniXNU"
    commit = kernel_src_pins()["grayawa/Gaokun3-UniXNU"]
    require(read("git", "-C", src, "rev-parse", "HEAD") == commit, "GENI source drift")
    source = read(
        "git",
        "-C",
        src,
        "show",
        commit + ":UniXNU-gaokun3/drivers/GaokunR3Support/GaokunI2cTouch.cpp",
    )
    # Only the SC8280XP GENI transport and HID parser. No iPadOS control
    # endpoints, synthetic input or other board probes.
    body = source[
        source.index(
            "namespace {", source.index("// PART 2: Qualcomm SC8280XP")
        ) : source.index("static uint32_t g_touchRot")
    ]
    body = body.replace(
        "mem->map(kIOMapInhibitCache)", "mem->map(kIOMapAnywhere | kIOMapInhibitCache)"
    )
    (out / "GaokunGeni.inc").write_text(
        "// SPDX-License-Identifier: BSD-2-Clause-Patent\n"
        + body
        + "static char g_touch_diag[256]={};\n}\n"
    )


def verify_hid(obj, prior, vtable="__ZTV11GaokunTouch"):
    spec = json.loads(release_os.fixture("hid-device") if release_os.ACTIVE else
        (X / "src/UniXNU-sheng/scripts/hid-device-26C5035r.json").read_text()
    )
    require(
        spec["kernelcache_sha256"]
        == (release_os.KC if release_os.ACTIVE else "d1003b5143ffd88439b4d45b6017f587171cfe6855660bed05370a2ea5db9fe9"),
        "HID kernel mismatch",
    )
    slots = spec["slots"]
    blob = obj.read_bytes()
    require(
        len(slots) == 334 and int(spec["instance_size"], 16) == 208,
        "IOHIDDevice layout changed",
    )
    entries = object_vtable(blob, object_symbols(blob), vtable, len(slots))
    require(len(entries) == len(slots) and all(entries), "truncated touch vtable")
    symbols = {
        s: int(addr, 16)
        for addr, s in re.findall(r"^([a-f0-9]+) A (\S+)$", prior, re.MULTILINE)
    }
    for index, ((target, disc), (name, word)) in enumerate(
        zip(slots, entries, strict=True)
    ):
        require(
            word >> 63
            and word >> 48 & 1
            and not (word >> 49 & 3)
            and word >> 32 & 65535 == int(disc, 16),
            f"touch HID slot {index} signature {name}",
        )
        if "11IOHIDDevice" in name:
            require(
                (release_os.symbols().get(name) if release_os.ACTIVE else symbols.get(name + ".original"))
                == int(target, 16) + int(spec["collection_slide"], 16),
                f"touch HID slot {index} binding {name}",
            )
    print("Gaokun HID verified", len(entries), "slots")
