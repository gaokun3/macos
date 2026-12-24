"""Build the board's optional native Accessibility Keyboard agent, never run it."""

import os
import plistlib
import re
import struct
import subprocess as sp
import sys
import tempfile
import uuid
from pathlib import Path

from d30 import R, digest, require

SOURCE = R / "board/gaokun3/osk"
EXE = "gaokun-osk"
LABEL = "org.gaokun3.osk"
PLIST = LABEL + ".plist"
ENT = {"com.apple.private.accessibility.visuals": True}
TRUST = "Keyboard.trustcache"
MARKER = b"/System/Volumes/Data/Library/LaunchAgents/org.gaokun3.osk.plist\0"
LEGACY_KERNEL = "a7a3a1acdbadd1f8fa21ba019a31f6cbfdc4672f708f187c28c4f4ebacbb07c3"
LEGACY_EXE = "72e79df36201c0181e118518642b9e4a82ad6fda486be2f9f7b62bbd81086292"
LOGIN_EXE = "9743fc5b4208fb30c56e95f1f4d782b7de3d95e67d59b78f907cddc3fedafda1"
UUID_EXE = "f1b724011b568adbbd7e6a0b7a7064c12a429791847e4463b335e8634e925d15"


def image_uuid(code):
    """The #7713 agent passed codesign but dyld rejected its missing LC_UUID."""
    require(len(code) >= 32, "truncated OSK image")
    magic, cpu, subtype, kind, count, size = struct.unpack_from("<6I", code)
    require(
        (magic, cpu, subtype & 0xFFFFFF, kind) == (0xFEEDFACF, 0x100000C, 2, 2),
        "OSK requires an arm64e executable",
    )
    off, end = 32, 32 + size
    require(end <= len(code) and count <= size // 8, "OSK load command bounds")
    identity = None
    for _ in range(count):
        require(off + 8 <= end, "truncated OSK command")
        cmd, n = struct.unpack_from("<II", code, off)
        require(n >= 8 and n % 8 == 0 and off + n <= end, "invalid OSK command")
        if cmd == 0x1B:  # LC_UUID, mach-o/loader.h
            require(n == 24 and identity is None, "invalid or duplicate LC_UUID")
            identity = uuid.UUID(bytes=code[off + 8 : off + n])
        off += n
    require(off == end, "OSK load commands do not fill sizeofcmds")
    require(identity is not None and identity.int, "missing or null LC_UUID")
    return str(identity)


def validate(directory, kernel=None, *, installed=False):
    exe = directory / EXE
    plist = directory / PLIST
    config = plistlib.loads(plist.read_bytes())
    require(
        config
        == {
            "Label": LABEL,
            "ProgramArguments": ["/Library/Gaokun3/" + EXE],
            "LimitLoadToSessionType": ["LoginWindow", "Aqua"],
            "RunAtLoad": True,
            "KeepAlive": {"SuccessfulExit": False},
            "ThrottleInterval": 10,
        },
        "unexpected OSK job",
    )
    sp.run(["codesign", "--verify", "--strict", exe], check=True)
    info = sp.check_output(["codesign", "-dvvv", exe], stderr=sp.STDOUT, text=True)
    ent = sp.check_output(
        ["codesign", "-d", "--entitlements", ":-", exe], stderr=sp.DEVNULL
    )
    require(
        "thin (arm64e)" in info
        and f"Identifier={LABEL}\n" in info
        and plistlib.loads(ent) == ENT,
        "unexpected OSK signature or entitlements",
    )
    code = exe.read_bytes()
    if installed and directory.name == LEGACY_KERNEL and digest(exe) == LEGACY_EXE:
        # Only permit comparison with the known failed image already on p5.
        print("Readback of #7713 OSK without LC_UUID (not a deployable candidate)")
    else:
        print("Verified OSK LC_UUID", image_uuid(code))
        # #7713 also passed strict codesign verification. Ask the loader's
        # validator to check the signed executable without running it.
        sp.run(["xcrun", "dyld_info", "-validate_only", exe], check=True)
    require(
        len(code) < 128 * 1024
        and all(
            s + b"\0" in code
            for s in (
                b"kern.bootargs",
                b"UAVirtualKeyboardSetEnabled",
                b"UAVirtualKeyboardIsEnabled",
                b"GaokunKeyboardReady",
                b"UASwitchControlIsEnabled",
            )
        ),
        "missing OSK controls",
    )
    if kernel is not None:
        require(
            MARKER in kernel and code in kernel and plist.read_bytes() in kernel,
            "OSK executable or agent is not bound to this kernel",
        )
    return re.search(r"^CDHash=([a-f0-9]{40})$", info, re.MULTILINE)[1]


def stage(out):
    with tempfile.TemporaryDirectory(dir=out) as folder:
        work = Path(folder)
        ent = work / "agent.entitlements"
        ent.write_bytes(plistlib.dumps(ENT))
        sdk = sp.check_output(
            ["xcrun", "--sdk", "macosx", "--show-sdk-path"], text=True
        ).strip()
        sp.run(
            [
                "xcrun",
                "--sdk",
                "macosx",
                "clang",
                "-target",
                "arm64e-apple-macos14.0",
                "-isysroot",
                sdk,
                "-fobjc-arc",
                "-fblocks",
                "-O2",
                "-Wall",
                "-Wextra",
                "-Werror",
                SOURCE / "gaokun-osk.m",
                "-framework",
                "CoreFoundation",
                "-framework",
                "Foundation",
                "-framework",
                "AppKit",
                "-framework",
                "CoreGraphics",
                "-framework",
                "IOKit",
                "-o",
                work / EXE,
            ],
            check=True,
        )
        sp.run(
            [
                "codesign",
                "--force",
                "--sign",
                "-",
                "--identifier",
                LABEL,
                "--entitlements",
                ent,
                "--timestamp=none",
                work / EXE,
            ],
            check=True,
        )
        (work / PLIST).write_bytes((SOURCE / PLIST).read_bytes())
        cd = validate(work)
        header = work / "GaokunOskPayload.h"
        with header.open("w") as f:
            for n, filename in enumerate((EXE, PLIST)):
                f.write(f"static const uint8_t osk{n}[]={{\n")
                data = (work / filename).read_bytes()
                for start in range(0, len(data), 32):
                    f.write(",".join(str(b) for b in data[start : start + 32]) + ",\n")
                f.write("};\n")
        for name in (EXE, PLIST, header.name):
            os.replace(work / name, out / name)
        return cd


def build_cache(out):
    import desktop_addon

    cd = stage(out)
    sp.run(
        [
            sys.executable,
            desktop_addon.TOOLS / "trust-append-module.py",
            out / "Desktop.trustcache",
            out / TRUST,
            cd,
        ],
        check=True,
    )


def validate_cache(directory, kernel, *, installed=False):
    from desktop_addon import modules

    cd = validate(directory, kernel, installed=installed)
    old = modules((directory / "Desktop.trustcache").read_bytes())
    new = modules((directory / TRUST).read_bytes())
    require(
        len(new) == len(old) + 1 and new[:-1] == old, "changed existing trust modules"
    )
    v, _, count = struct.unpack_from("<I16sI", new[-1])
    require(
        (v, count) == (2, 1)
        and new[-1][24:] == bytes.fromhex(cd) + bytes([2, 0, 0, 0]),
        "unexpected keyboard trust entries",
    )
    print(
        "Verified one embedded arm64e OSK agent, plist and dedicated trust module", cd
    )


def check_policy():
    with tempfile.TemporaryDirectory() as folder:
        binary = Path(folder) / "osk-policy"
        sp.run(
            [
                "xcrun",
                "clang++",
                "-std=c++17",
                "-Wall",
                "-Wextra",
                "-Werror",
                SOURCE / "policy_test.cpp",
                "-o",
                binary,
            ],
            check=True,
        )
        sp.run([binary], check=True)


if __name__ == "__main__":
    check_policy()
    print("Verified signed keyboard agent", stage(Path(sys.argv[1])))
