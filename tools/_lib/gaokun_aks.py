# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Stage the opt-in macOS Keychain service in the current build directory."""
import subprocess
import tomllib

from paths import ROOT, SOURCES_LOCK
from stack import X, ensure_source

REPO = "UniXNU/AppleKeyStoreState"
HOOKS = ROOT / "board/gaokun3/package/GaokunKeyStoreHooks.inc"
DRIVER = "NativeKeyStoreEvents.cpp"
HEADER = "NativeKeyStoreRefKey.h"
# These anchors belong to the pinned Sheng recipe assembled by kernel_board.
OLD_BUILD = """print(run(['python3', ROOT / 'scripts/build-arm-driver.py', 'NativeKeyStoreEvents'], text=True), end='')
keyevents = ROOT / 'build/apple-key-store-state'"""
OLD_SOURCE = "ROOT / 'drivers/AppleKeyStoreState/NativeKeyStoreEvents.cpp',"
# Use a separate object directory and retain the arm64e deployment check.
# Limiting inlining keeps externalMethod within the 4 KiB frame budget.
BUILD = """from kernel_target import check_object
keyevents = OUT / 'system-keychain'
aks_obj = keyevents / 'NativeKeyStoreEvents.o'
compile_cpp(keyevents / 'NativeKeyStoreEvents.cpp', aks_obj,
            ['-mgeneral-regs-only', '-Os', '-fno-inline-functions', '-Wframe-larger-than=4096'])
check_object(aks_obj.read_bytes(), 'NativeKeyStoreEvents')"""


def stage_keychain(recipe, out):
    if recipe.count(OLD_BUILD) != 1 or recipe.count(OLD_SOURCE) != 1:
        raise ValueError("unexpected AppleKeyStoreState recipe")
    pin = tomllib.loads(SOURCES_LOCK.read_text())["system_keychain"]
    if pin["url"] != f"https://github.com/{REPO}.git":
        raise ValueError("unexpected system Keychain source")
    rev = pin["commit"]
    ensure_source(REPO, rev)
    src = X / "src" / REPO.split("/")[1]
    staged = out / "system-keychain"
    staged.mkdir(exist_ok=True)
    for name in (DRIVER, HEADER):
        data = subprocess.check_output(["git", "-C", src, "show", f"{rev}:{name}"])
        (staged / name).write_bytes(data)

    # kernel_board regenerates this probe from the pinned source on every build.
    probe = out / "KeyStoreProbe.cpp"
    probe.write_bytes(probe.read_bytes() + b"\n" + HOOKS.read_bytes())
    sources = f"keyevents / '{DRIVER}', keyevents / '{HEADER}',"
    return recipe.replace(OLD_BUILD, BUILD).replace(OLD_SOURCE, sources)
