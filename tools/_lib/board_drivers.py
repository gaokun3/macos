"""Isolated adapters from the pinned Gaokun3 R35 register drivers, never edit upstream."""

from paths import kernel_src_pins
import json

from d30 import R, require
from stack import X, read, run

ROOT = R / "board/gaokun3"
R35 = X / "src/Gaokun3-UniXNU"
REF = kernel_src_pins()["grayawa/Gaokun3-UniXNU"]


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
        "GaokunRtc.cpp",
    ):
        (out / name).write_text(source(name))
    for patch in ("backlight", "battery", "buttons", "buttons-wake", "rtc"):
        run(
            "git",
            "apply",
            "--no-index",
            ROOT / "patches/r35" / (patch + ".patch"),
            cwd=out,
        )
    for name in ("GaokunBacklight.cpp", "GaokunEcBattery.cpp", "GaokunButtons.cpp", "GaokunRtc.cpp"):
        s = (out / name).read_text()
        require(
            "NativeSandboxGrant" not in s
            and "inject_power_tap" not in s
            and "crash_hud" not in s,
            name,
        )
    # On macOS a Keyboard Power usage is an actual power button. Use the
    # sheng macOS keyboard/relative pointer collections instead of the R35
    # iPadOS SmartCover descriptor. The controller transport stays USB MP.
    sheng = X / "src/UniXNU-sheng"
    rev = kernel_src_pins()["UniXNU/UniXNU-sheng"]

    def pinned(name):
        return read("git", "-C", sheng, "show", f"{rev}:package/{name}")

    cover = pinned("KeyboardCover.cpp")
    descriptor = cover[
        cover.index("#define FINGER ") : cover.index(
            "[[maybe_unused]] constexpr uint8_t kKeyboardId"
        )
    ]
    require(
        "kDescriptor[] COVER_CONST" in descriptor and "0x85, 0x1a" in descriptor,
        "unexpected sheng keyboard descriptor",
    )
    codec = pinned("Wn8030.c")
    # Only the pure motion/scroll codec. Neither the I2C firmware driver
    # nor raw contact diagnostics are part of this build.
    put = next(l for l in codec.splitlines() if l.startswith("static void put_le16("))
    pointer = codec[codec.index("#define WN8030_SCROLL_COUNTS ") :]
    require(
        "wn8030_pointer_report_at(" in pointer and "census" not in pointer,
        "unexpected pointer implementation",
    )
    (out / "Wn8030.h").write_text(pinned("Wn8030.h") + "\n")
    (out / "GaokunCoverDescriptor.inc").write_text(
        "// SPDX-License-Identifier: BSD-2-Clause-Patent\n"
        "// Adapted from pinned UniXNU-sheng KeyboardCover.cpp and Wn8030.c.\n"
        '#include "Wn8030.h"\n#define NATIVE_COVER_POINTER 1\n'
        + descriptor.replace("kDescriptor[]", "smartCoverDescriptor[]")
        + "\n#undef FINGER\n#undef COVER_CONST\n#undef NATIVE_COVER_POINTER\n"
        + put
        + "\n"
        + pointer
        + "\n"
    )
