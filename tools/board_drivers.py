"""Isolated adapters from the pinned Gaokun3 R35 register drivers, never edit upstream."""

import json

from d30 import R, require
from stack import X, read, run

ROOT = R / "board/gaokun3"
R35 = X / "src/Gaokun3-UniXNU"
REF = json.loads((R / "sources.json").read_text())["grayawa/Gaokun3-UniXNU"]


def source(name):
    return (
        read(
            "git",
            "-C",
            R35,
            "show",
            REF + ":UniXNU-gaokun3/drivers/GaokunR3Support/" + name,
        )
        + "\n"
    )


def prepare(out):
    for name in (
        "GaokunSpmi.h",
        "GaokunBacklight.cpp",
        "GaokunEcBattery.cpp",
        "GaokunButtons.cpp",
    ):
        (out / name).write_text(source(name))
    for patch in ("backlight", "battery", "buttons"):
        run(
            "git",
            "apply",
            "--no-index",
            ROOT / "patches/r35" / (patch + ".patch"),
            cwd=out,
        )
    for name in ("GaokunBacklight.cpp", "GaokunEcBattery.cpp", "GaokunButtons.cpp"):
        s = (out / name).read_text()
        require(
            "NativeSandboxGrant" not in s
            and "inject_power_tap" not in s
            and "crash_hud" not in s,
            name,
        )
    hid = source("NativeHidInput.cpp")
    descriptor = hid[
        hid.index("#define SC_FINGER_DESC") : hid.index("class GaokunSmartCoverHid")
    ]
    (out / "GaokunCoverDescriptor.inc").write_text(
        "// SPDX-License-Identifier: BSD-2-Clause-Patent\n" + descriptor
    )
