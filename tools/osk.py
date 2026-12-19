"""Build the board's optional native Accessibility Keyboard agent, never run it."""

import os
import plistlib
import re
import struct
import subprocess as sp
import sys
import tempfile
from pathlib import Path

from d30 import R, require

SOURCE = R / "board/gaokun3/osk"
EXE = "gaokun-osk"
LABEL = "org.gaokun3.osk"
PLIST = LABEL + ".plist"
ENT = {"com.apple.private.accessibility.visuals": True}
TRUST = "Keyboard.trustcache"
MARKER = b"/System/Volumes/Data/Library/LaunchAgents/org.gaokun3.osk.plist\0"


def validate(directory, kernel=None):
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
                "IOKit",
                "-Wl,-no_uuid",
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


def validate_cache(directory, kernel):
    from desktop_addon import modules

    cd = validate(directory, kernel)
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
