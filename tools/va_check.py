"""Check the final Mach-O user/kernel VA widths and page geometry against D30."""

import json
import re
import struct

from d30 import HASH, digest, require
from stack import R, read
from storage import LLVM, D


def inspect(image):
    nm = read(LLVM / "llvm-nm", "--defined-only", image)
    with image.open("rb") as f:
        magic, _, _, _, count = struct.unpack("<5I", f.read(20))
        require(magic == 0xFEEDFACF, "not Mach-O")
        off = 32
        segs = []
        for _ in range(count):
            f.seek(off)
            cmd, size = struct.unpack("<II", f.read(8))
            if cmd == 25:
                f.seek(off + 24)
                va, _, base, nbytes = struct.unpack("<QQQQ", f.read(32))
                segs.append((va, base, nbytes))
            off += size

        def get(name, n):
            sym = int(re.search(r"^([a-f0-9]+) [sST] _" + name + "$", nm, re.MULTILINE)[1], 16)
            for va, base, size in segs:
                if va <= sym and sym + n <= va + size:
                    f.seek(base + sym - va)
                    return f.read(n)
            raise ValueError(name)

        def width(name):
            bti, mov, ret = struct.unpack("<3I", get(name, 12))
            require(
                bti == 0xD503245F and ret == 0xD65F03C0 and (mov & 0xFFE0001F) == 0x52800000,
                "unexpected width instruction",
            )
            return (mov >> 5) & 0xFFFF

        def attr_mask(name):
            attr = get(name, 120)
            require(struct.unpack_from("<3Q", attr, 88) == (16384, 16384, 14), "non-16K pmap")
            return hex(struct.unpack_from("<Q", attr, 112)[0])

        separate = bool(re.search(r"^[a-f0-9]+ [sS] _gaokun3_kernel_pt_attr$", nm, re.MULTILINE))
        return {
            "user_mask": attr_mask("pmap_pt_attr_16k"),
            "kernel_mask": attr_mask("gaokun3_kernel_pt_attr" if separate else "pmap_pt_attr_16k"),
            "separate_attributes": separate,
            "user_bits": width("pmap_user_va_bits"),
            "kernel_bits": width("pmap_kernel_va_bits"),
            "entries": int.from_bytes(get("arm64_root_pgtable_num_ttes", 8), "little"),
            "root_bytes": int.from_bytes(get("arm_pt_root_size", 4), "little"),
            "sha256": digest(image),
        }


def compare():
    key = "EFI/UniXNU/Payloads/kernel-test.macho"
    d30 = max((R / ".local/backups").glob("D30-Screen-*")) / key
    require(digest(d30) == HASH[key], "D30 reference mismatch")
    images = {
        k: inspect(img)
        for k, img in (
            ("D30", d30),
            ("control", D / "cache/kernel.macho"),
            ("candidate", D / "cache-va/kernel.macho"),
        )
    }
    for name, record in images.items():
        old = name == "control"
        require(
            record["separate_attributes"] == (not old)
            and record["user_mask"] == hex((1 << record["user_bits"]) - 1)
            and record["kernel_mask"] == hex((1 << record["kernel_bits"]) - 1),
            "TTBR mask mismatch",
        )
        require(
            [record[k] for k in ("user_bits", "kernel_bits", "entries", "root_bytes")]
            == ([39, 39, 8, 64] if old else [47, 39, 2048, 16384]),
            "unexpected " + name + " geometry " + str(record),
        )
    return images


if __name__ == "__main__":
    print(json.dumps(compare(), indent=2))
