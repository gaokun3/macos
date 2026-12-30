"""Compile the opt-in internal USB MP host with this board's XNU compiler and verify the 26C5035r ABI."""

import release_apfs as release_os
import hashlib
import json
import re
import struct

from d30 import HASH, KERNEL, digest, require
from device_abi import LLVM, macho, object_symbols, object_vtable
from kernel_board import kernel_cpp
from paths import kernel_src_pins, optional_d30_backup
from rebuild import T
from stack import R, X, read

# AppleUSBHostController introduces this method. The short sheng declaration
# derives directly from IOService. Use sheng's typed alias convention so that
# clang emits the introducing method's actual discriminator for the override.
DEVICE_SLOT = 299
APPLE_DEVICE = "__ZN22AppleUSBHostController21createIOUSBHostDeviceE31tInternalUSBHostConnectionSpeedtj"
DEVICE_ALIAS = "__ZN12AppleUSBXHCI27createIOUSBHostDevice_19740Ejtj"
DEVICE_OVERRIDE = "__ZN15GaokunCoverHost27createIOUSBHostDevice_19740Ejtj"
BUFFER_SLOT = 335
APPLE_BUFFER = "__ZN12AppleUSBXHCI14createIOBufferEjy"
BUFFER_ALIAS = "__ZN12AppleUSBXHCI19createIOBuffer_8006Ejy"
BUFFER_OVERRIDE = "__ZN15GaokunCoverHost19createIOBuffer_8006Ejy"
DMA_SLOT = 336
APPLE_DMA = "__ZN12AppleUSBXHCI13getDMACommandEjj"
DMA_ALIAS = "__ZN12AppleUSBXHCI19getDMACommand_74006Ejj"
DMA_OVERRIDE = "__ZN15GaokunCoverHost19getDMACommand_74006Ejj"
DMA_FACTORY = (
    "__ZN32AppleUSBHostControllerDMACommand11withServiceEPFbP12IODMACommand"
    "NS0_9Segment64EPvjEPFbP8OSObjectS2_jbEP22AppleUSBHostControllerNS0_14MappingOptionsES3_"
)
# 26C5035r symbols and the pinned sheng vtable agree on both methods.
# Keep the original unsigned long long base argument (Itanium 'y').
MMIO32 = {
    418: ("9regRead32Eyj", 0xF0A1, "uint32_t regRead32(uint64_t,uint32_t)"),
    420: ("10regWrite32Eyjj", 0xCF44, "void regWrite32(uint64_t,uint32_t,uint32_t)"),
}

# 26C5035r AppleUSBHostController. Do not derive the private ring policy
# from createIOBuffer: that method consumes a different word at 0x5b0.
RING_OPTIONS = 0x5AC
MAPPER = 0x310
XHCI_TAG = 0x5B4


def verify_ring_policy(data, segs, symbols, base, caller_dma):
    """Verify the pinned init, descriptor call sites and AC64 selector."""

    def word(va, fmt="<I"):
        for x, _, z, size in segs:
            if x <= va and va + struct.calcsize(fmt) <= x + size:
                return struct.unpack_from(fmt, data, z + va - x)[0]
        raise ValueError(f"unmapped MP ABI address {va:#x}")

    def check(pc, *expected):
        for i, insn in enumerate(expected):
            require(word(pc + i * 4) == insn, f"MP DMA ABI drift at {pc + i * 4:#x}")

    def import_stub(call, opcode):
        # The stub and GOT move between Apple builds. Decode B/BL, ADRP
        # X17 and ADD X17,X17, then validate the authenticated import.
        branch = word(call)
        check(call, opcode | (branch & 0x3FFFFFF))
        target = call + (((branch & 0x3FFFFFF) ^ 0x2000000) - 0x2000000) * 4
        adrp, add = word(target), word(target + 4)
        require(adrp & 0x9F00001F == 0x90000011 and add & 0xFFC003FF == 0x91000231,
                "MP authenticated stub registers")
        check(target + 8, 0xF9400230, 0xD71F0A11)
        pages = ((adrp >> 5 & 0x7FFFF) << 2) | (adrp >> 29 & 3)
        address = (target & ~4095) + ((pages ^ 0x100000) - 0x100000) * 4096 + (add >> 10 & 4095)
        return target, word(address, "<Q")

    if caller_dma:
        # Slot 336 creates a fresh Apple command with MappingOptions=0.
        # Check the mapping argument, import, and returnDMACommand release.
        get = symbols[APPLE_DMA]
        check(get + 0xD0, 0xAA1003E0, 0xAA1303E2, 0x52800003, 0xD2800004)
        _, factory = import_stub(get + 0xF8, 0x14000000)
        require(
            factory >> 63 and base + (factory & 0x3FFFFFFF) == symbols[DMA_FACTORY],
            "MP client DMA factory changed",
        )
        put = symbols["__ZN12AppleUSBXHCI16returnDMACommandEP12IODMACommand"]
        check(
            put + 0x18,
            0xF8428E08,
            0xAA1003E2,
            0xAA0803F0,
            0xAA0103E0,
            0xAA0203F1,
            0xF2E750F1,
            0xD71F0A11,
        )

    # MOV 0x703 / MOV 3 / CSEL, then STR W8, [X19, #ringOptions].
    init = symbols["__ZN22AppleUSBHostController4initEP12OSDictionary"]
    check(
        init + 0x5E8,
        0x5280E068,
        0xF9400809,
        0xF275013F,
        0x52800069,
        0x1A880128,
        0xB9000268 | ((RING_OPTIONS // 4) << 10),
    )
    check(
        symbols["__ZN12AppleUSBXHCI4initEP12OSDictionary"] + 0x38,
        0x52884B08,
        0x72AAAA68,
        0xB9000268 | ((XHCI_TAG // 4) << 10),
    )

    # The same import is used by all six allocations. Validate both the
    # branch to the stub and its authenticated fileset pointer.
    start = symbols["__ZN12AppleUSBXHCI5startEP9IOService"]
    stub, pointer = import_stub(start + 0x1AEC, 0x94000000)
    require(
        pointer >> 63
        and base + (pointer & 0x3FFFFFFF)
        == symbols[
            "__ZN37AppleUSBHostDMABufferMemoryDescriptor17inTaskWithOptionsEP4taskjmmjP8IOMapper"
        ],
        "MP DMA allocator target",
    )
    load = 0xB9400000 | ((RING_OPTIONS // 4) << 10)
    start = symbols["__ZN12AppleUSBXHCI5startEP9IOService"]
    for at, reg, call in (
        (0x1AA0, 22, 0x1AEC),
        (0x21B8, 23, 0x2208),
        (0x2384, 23, 0x23E0),
    ):
        check(start + at, load | (19 << 5) | reg)
        check(start + call - 20, 0xF9400265 | ((MAPPER // 8) << 10))
    intr = symbols[
        "__ZN23AppleUSBXHCIInterrupter18initWithParametersEP12AppleUSBXHCIjP8IOMapper"
    ]
    for at in (0x90, 0xF0):
        check(intr + at, 0xF9400A68, load | (8 << 5) | 23)
    cmd = symbols[
        "__ZN23AppleUSBXHCICommandRing18initWithParametersEP12AppleUSBXHCIP23AppleUSBXHCIInterrupterjP8IOMapper"
    ]
    check(cmd + 0xE8, 0xF9400A68, load | (8 << 5) | 8, 0xB9001A68)
    check(cmd + 0x14C, 0xB9401A77)
    check(symbols["__ZN12AppleUSBXHCI12createTDPoolEv"] + 4, load | 1)
    for call in (
        start + 0x1AEC,
        start + 0x2208,
        start + 0x23E0,
        intr + 0xE0,
        intr + 0x138,
        cmd + 0x198,
    ):
        check(call, 0x94000000 | ((stub - call) // 4))
        require(
            any(
                word(call - d)
                == 0xAA0003E1 | ((22 if call == start + 0x1AEC else 23) << 16)
                for d in (8, 12, 16)
            ),
            "MP DMA options not passed in x1",
        )
    # cacheCapabilityRegisters copies slot 418 reads to +1584. Selector
    # zero in hasCapability uses HCCPARAMS1 (+16) bit zero for 32/64 bits.
    cache = symbols["__ZN12AppleUSBXHCI24cacheCapabilityRegistersEv"]
    check(cache + 0xAC, 0x9118C277)
    check(
        cache + 0xFC,
        0x91344208,
        0xF9468A09,
        0xAA1303E0,
        0xAA1403E2,
        0xAA0803F1,
        0xF2FE1431,
        0xD73F0931,
        0xB8346AE0,
    )
    cap = symbols["__ZNK12AppleUSBXHCI13hasCapabilityENS_11tCapabilityE"]
    check(cap + 8, 0xB9464008)
    check(cap + 0x11C, 0xD503249F, 0x12000100, 0xD65F03C0, 0xDC)
    print("Verified MP ring options, six DMA call sites and AC64")


def header(dest):
    sheng = X / "src/UniXNU-sheng"
    rev = kernel_src_pins()["UniXNU/UniXNU-sheng"]

    def blob(name):
        return read("git", "-C", sheng, "show", f"{rev}:scripts/{name}")

    spec = json.loads(release_os.fixture("usb-xhci") if release_os.ACTIVE else blob("usb-xhci-26C5035r.json"))
    require(
        spec["kernelcache_sha256"]
        == (release_os.KC if release_os.ACTIVE else "d1003b5143ffd88439b4d45b6017f587171cfe6855660bed05370a2ea5db9fe9"),
        "wrong xHCI kernel",
    )
    src = blob("build-gop-legacy-display-27.py")
    # Reuse sheng's exact IOService overrides. Tail method names, types and
    # clang ABI discriminators are specific to this macOS build.
    require(
        spec["methods"][str(DEVICE_SLOT)]["name"] == "opaque299_340410"
        and int(spec["slots"][DEVICE_SLOT][1], 16) == 0x327,
        "unexpected AppleUSBHostController device factory contract",
    )
    require(
        spec["methods"][str(BUFFER_SLOT)]["name"] == "opaque335_194973"
        and int(spec["slots"][BUFFER_SLOT][1], 16) == 0xCBE1,
        "unexpected AppleUSBHostController allocator contract",
    )
    require(
        spec["methods"][str(DMA_SLOT)]["name"] == "opaque336_136249"
        and int(spec["slots"][DMA_SLOT][1], 16) == 0x6263,
        "unexpected USB client DMA contract",
    )
    text = [
        "#pragma once",
        "#include <IOKit/IOService.h>",
        "#include <IOKit/IOBufferMemoryDescriptor.h>",
        "#include <IOKit/IODMACommand.h>",
        "class IOUSBHostDevice;",
        "#define XHCI_CREATE_USB_DEVICE createIOUSBHostDevice_19740",
        'static_assert(__builtin_ptrauth_string_discriminator("_ZN22AppleUSBHostController21createIOUSBHostDeviceE31tInternalUSBHostConnectionSpeedtj")==0x327);',
        f'static_assert(__builtin_ptrauth_string_discriminator("{DEVICE_ALIAS[1:]}")==0x327);',
        "#define XHCI_GET_DMA_COMMAND getDMACommand_74006",
        'static_assert(__builtin_ptrauth_string_discriminator("_ZN22AppleUSBHostController13getDMACommandEjj")==0x6263);',
        f'static_assert(__builtin_ptrauth_string_discriminator("{DMA_ALIAS[1:]}")==0x6263);',
        "#define XHCI_CREATE_IO_BUFFER createIOBuffer_8006",
        'static_assert(__builtin_ptrauth_string_discriminator("_ZN22AppleUSBHostController14createIOBufferEjy")==0xcbe1);',
        f'static_assert(__builtin_ptrauth_string_discriminator("{BUFFER_ALIAS[1:]}")==0xcbe1);',
    ]
    for slot, macro in spec["macros"].items():
        text.append(f"#define {macro} {spec['methods'][slot]['name']}")
    a = src.index("class AppleUSBXHCI : public IOService {{")
    b = src.index("'''", a)
    layout = src[a:b]
    pad = (
        "unsigned char originalPrivate[{xhci_abi['instance_size']}-sizeof(IOService)];"
    )
    require(layout.count(pad) == 1, "wrong xHCI storage declaration")
    # Only the ring policy word is writable through this declaration.
    text.append(
        layout.replace(
            pad,
            f"""unsigned char originalPrefix[{MAPPER}-sizeof(IOService)];
 protected:
 uintptr_t mpMapper;
 unsigned char originalBeforeOptions[{RING_OPTIONS - MAPPER - 8}];
 IOOptionBits mpRingOptions;
 unsigned char originalBetweenOptions[{XHCI_TAG - RING_OPTIONS - 4}];
 uint32_t mpTag;
 unsigned char originalTail[{spec["instance_size"]}-{XHCI_TAG + 4}];""",
        )
        .replace("{{", "{")
        .replace("{xhci_abi['instance_size']}", spec["instance_size"])
    )
    for i in range(spec["base_slots"], len(spec["slots"])):
        if i in MMIO32:
            suffix, tag, declaration = MMIO32[i]
            require(int(spec["slots"][i][1], 16) == tag, f"wrong MMIO tag {i}")
            text.append(
                f' static_assert(__builtin_ptrauth_string_discriminator("_ZN12AppleUSBXHCI{suffix}")=={tag});'
            )
            text.append(f" virtual {declaration};")
            continue
        if i == DEVICE_SLOT:
            text.append(
                " virtual IOUSBHostDevice *XHCI_CREATE_USB_DEVICE(uint32_t, uint16_t, uint32_t);"
            )
            continue
        if i == DMA_SLOT:
            text.append(" virtual IODMACommand *XHCI_GET_DMA_COMMAND(UInt32,UInt32);")
            continue
        if i == BUFFER_SLOT:
            text.append(
                " virtual IOBufferMemoryDescriptor *XHCI_CREATE_IO_BUFFER(IOOptionBits, mach_vm_size_t);"
            )
            continue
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
    if release_os.ACTIVE:
        release_os.verify_xhci(spec)
        body = release_os.symbols()
        addresses = {n if n.startswith("__ZTV") or n.endswith("gMetaClassE") else n + ".original": v for n, v in body.items()}
    else:
        d30_dir = optional_d30_backup()
        require(d30_dir is not None, "D30-Screen backup required when release_os.ACTIVE is False")
        prior = d30_dir / KERNEL
        require(digest(prior) == HASH[KERNEL], "D30 mismatch")
        original = read(LLVM / "llvm-nm", "--defined-only", prior)
        addresses = {
            n: int(addr, 16)
            for addr, n in re.findall(r"^([a-f0-9]+) A (\S+)$", original, re.MULTILINE)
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
        if index in (DEVICE_SLOT, BUFFER_SLOT, DMA_SLOT) or index in MMIO32:
            if index == DEVICE_SLOT:
                original_sym, override = APPLE_DEVICE, DEVICE_OVERRIDE
            elif index == BUFFER_SLOT:
                original_sym, override = APPLE_BUFFER, BUFFER_OVERRIDE
            elif index == DMA_SLOT:
                original_sym, override = APPLE_DMA, DMA_OVERRIDE
            else:
                suffix = MMIO32[index][0]
                original_sym = "__ZN12AppleUSBXHCI" + suffix
                override = "__ZN15GaokunCoverHost" + suffix
            addr = int(target, 16) + slide
            require(
                sym == override
                and (body.get(original_sym) == addr or (release_os.ACTIVE and index in MMIO32 and original_sym not in body))
                and any(n == "__ZTV12AppleUSBXHCI" and k == 1 for n, _, k in symbols),
                f"wrong MP override or base symbol at {index}",
            )
            # -fapple-kext lowers qualified calls through the original vtable.
            asm = read(
                LLVM / "llvm-objdump", "--macho", "-dr", "--no-show-raw-insn", obj
            )
            method = asm.split(override + ":", 1)[1].split("\n_", 1)[0]
            offset = hex(16 + 8 * index)
            require(
                "__ZTV12AppleUSBXHCI@GOTPAGE" in method
                and re.search(r"ldr\s+x\d+, \[x\d+, #" + offset + r"\]", method)
                and re.search(
                    rf"movk\s+x\d+, #{disc}, lsl #48\s+[\da-f]+:\s+(?:blraa|braa)\s", method
                ),
                f"base dispatch offset or diversity changed at {index}",
            )
        elif "12AppleUSBXHCI" in sym:
            addr = int(target, 16) + slide
            require(
                addresses.get(sym + ".original", addr if release_os.ACTIVE else None) == addr,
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
COVER_RESET = "__ZN15IOUSBHostDevice5resetEv"
PIPE_IMPORTS = {
    "__ZN18IOUSBHostInterface13deviceRequestERN11StandardUSB13DeviceRequestEPvRjj",
    "__ZN18IOUSBHostInterface8copyPipeEh",
    "__ZN18IOUSBHostInterface14createIOBufferEjy",
    "__ZN18IOUSBHostInterface13setIdlePolicyEj",
    "__ZN13IOUSBHostPipe13setIdlePolicyEj",
    "__ZN13IOUSBHostPipe2ioEP18IOMemoryDescriptorjP19IOUSBHostCompletionj",
    "__ZN13IOUSBHostPipe5abortEjiP9IOService",
}


def pipe_symbols(native, symbols):
    used = {n for n in native if "IOUSBHost" in n}
    require(
        used == (PIPE_IMPORTS | {COVER_RESET}) and used <= symbols.keys(), "unverified USB pipe import"
    )
    return {name: symbols[name] for name in used}


def verify_final(data, nm, links):
    # The Apple classes live in the input collection. Some imported xHCI
    # names are opaque ABI labels. Check the actual signed vtable words.
    spec = json.loads(
        release_os.fixture("usb-xhci") if b"macOS 27.3 26C62" in data else (X / "src/UniXNU-sheng/scripts/usb-xhci-26C5035r.json").read_text()
    )
    hid = json.loads(
        release_os.fixture("hid-device") if b"macOS 27.3 26C62" in data else (X / "src/UniXNU-sheng/scripts/hid-device-26C5035r.json").read_text()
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
        if "_gaokun_trackpad_stats" in symbols:
            require(
                "__ZTV14GaokunTrackpad" in symbols
                and blob[89:94] == b"\xc0\x05\x01\x09\x02"
                and b"Huawei Magnetic Keyboard Trackpad\0" in data
                and b"AppleMultitouchTrackpadHIDEventDriver\0" in data,
                "missing native cover trackpad or keyboard collection boundary",
            )
            print("Verified separate keyboard and trackpad support with fallback mouse")
        else:
            print("Verified macOS cover keyboard and relative mouse, no Keyboard Power collection")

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
    mmio = any("__ZN15GaokunCoverHost" + m[0] in symbols for m in MMIO32.values())
    dev = DEVICE_OVERRIDE in symbols
    wc = BUFFER_OVERRIDE in symbols
    caller_dma = DMA_OVERRIDE in symbols
    require(not mmio or wc, "partial MP host overrides")
    require(not caller_dma or mmio, "missing MP ring checks for client DMA")
    if wc:
        host = table("15GaokunCoverHost", spec["slots"])
        if dev:
            require(
                xhci[DEVICE_SLOT]
                == symbols.get(APPLE_DEVICE)
                == int(spec["slots"][DEVICE_SLOT][0], 16)
                + int(spec["collection_slide"], 16)
                and host[DEVICE_SLOT] == symbols[DEVICE_OVERRIDE] != xhci[DEVICE_SLOT],
                "wrong USB device factory slot or Apple base target",
            )
            print(
                "Verified createIOUSBHostDevice slot 299, PAC 0x327 and Apple base target"
            )
        require(
            xhci[BUFFER_SLOT]
            == symbols.get(APPLE_BUFFER)
            == int(spec["slots"][BUFFER_SLOT][0], 16)
            + int(spec["collection_slide"], 16)
            and host[BUFFER_SLOT] == symbols.get(BUFFER_OVERRIDE)
            and host[BUFFER_SLOT] != xhci[BUFFER_SLOT],
            "final xHCI slot 335 does not match WC subclass and original allocator",
        )
        print(
            "Verified createIOBuffer slot 335, PAC 0xcbe1 and original call target"
        )
        if mmio:
            verify_ring_policy(data, segs, symbols, base, caller_dma)
            if caller_dma:
                require(
                    xhci[DMA_SLOT]
                    == symbols.get(APPLE_DMA)
                    == int(spec["slots"][DMA_SLOT][0], 16)
                    + int(spec["collection_slide"], 16)
                    and host[DMA_SLOT] == symbols[DMA_OVERRIDE] != xhci[DMA_SLOT],
                    "wrong MP caller DMA slot or Apple base target",
                )
                print(
                    "Verified getDMACommand slot 336, PAC 0x6263 and Apple DMA factory"
                )
            for i, (suffix, _, _) in MMIO32.items():
                require(
                    xhci[i]
                    == symbols.get("__ZN12AppleUSBXHCI" + suffix)
                    == int(spec["slots"][i][0], 16) + int(spec["collection_slide"], 16)
                    and host[i] == symbols.get("__ZN15GaokunCoverHost" + suffix)
                    and host[i] != xhci[i],
                    f"wrong final xHCI MMIO slot {i}",
                )
            print(
                "Verified regRead32/Write32 slots 418/420 and original targets"
            )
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
    require(
        len(links)
        == 180 - int(dev) - int(wc) - int(caller_dma) - (len(MMIO32) if mmio else 0),
        "incomplete xHCI binding table",
    )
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
    sdk_hdrs = (
        read("xcrun", "--sdk", "macosx", "--show-sdk-path")
        + "/System/Library/Frameworks/Kernel.framework/Versions/A/Headers"
    )
    kernel_cpp(
        T,
        R / "board/gaokun3/native/GaokunCover.cpp",
        obj,
        [
            "-I" + str(out),
            "-isystem",
            sdk_hdrs,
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
            f"Checked {len(links)} named host bindings and 4 direct interface/pipe methods against the selected Apple kernel"
        )
