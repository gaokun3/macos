# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Exercise the actual experimental boot condition and the A6XX timestamp fix."""
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
TM = ROOT / "gpu/turnipmetal"


class TestTurnipMetal(unittest.TestCase):
    def test_desktop_launch_gate(self):
        with tempfile.TemporaryDirectory() as tmp:
            tree = Path(tmp)
            for filename in ("gpu/native/GaokunDesktop.cpp", "board/gaokun3/native/GaokunPolicy.cpp",
                             "board/gaokun3/patches/xnu/desktop-metal.patch", "tools/_lib/desktop_addon.py",
                             "tools/_lib/device_package.py"):
                target = tree / filename
                target.parent.mkdir(parents=True, exist_ok=True)
                target.write_bytes((ROOT / filename).read_bytes())
            for patch in ("display.patch", "package.patch"):
                with (TM / patch).open("rb") as stream:
                    subprocess.run(["patch", "-s", "--batch", "-F", "0", "-p1"],
                                   stdin=stream, cwd=tree, check=True)
            package = (tree / "tools/_lib/device_package.py").read_text()
            self.assertEqual(package.count('"gpu-bundle-system=1"'), 1)
            source = (tree / "tools/_lib/desktop_addon.py").read_text()
            self.assertIn("count = validate(addon,cache,base)", source)
            self.assertIn("addonFileCount={count}", source)
            self.assertIn("return GkImages::addonFileCount;",
                          (tree / "board/gaokun3/native/GaokunPolicy.cpp").read_text())
            patch = (tree / "board/gaokun3/patches/xnu/desktop-metal.patch").read_text()
            first = patch.split("--- a/bsd/kern/kern_mman.c")[0]
            block = "\n".join(row[1:] for row in first.splitlines()
                                if row.startswith("+") and not row.startswith("+++"))
            self.assertIn("native_gpu_addon_files == gaokun_gpu_file_count()", block)
            check = """
#include <assert.h>
static int count, launched, native_gpu_addon_stage, native_gpu_addon_status,
           native_gpu_addon_error, native_gpu_bundle_protect_error, native_gpu_addon_failed,
           native_gpu_addon_files, native_gpu_addon_written, native_gpu_addon_same;
int gaokun_gpu_file_count(void) {return count;}
void gaokun_gpu_launch(void) {++launched;}
static void install(void) {
""" + block + """
}
int main(void) {
    for (count=11;count<=12;++count)
    for (int actual=0;actual<14;++actual)
    for (int errors=0;errors<64;++errors) {
        native_gpu_addon_stage=(errors&1)?4:5;
        native_gpu_addon_status=errors&2;
        native_gpu_addon_error=errors&4;
        native_gpu_bundle_protect_error=errors&8;
        native_gpu_addon_failed=errors&16;
        native_gpu_addon_files=actual;
        native_gpu_addon_written=actual/2;
        native_gpu_addon_same=actual-native_gpu_addon_written-!!(errors&32);
        launched=0;
        install();
        assert(launched==(!errors && actual==count));
    }
}
"""
            subprocess.run(["cc", "-std=c11", "-x", "c", "-", "-o", str(tree / "gate")],
                           input=check, text=True, check=True)
            subprocess.run([tree / "gate"], check=True)

    def test_incompatible_barrier_removed(self):
        diff = (TM / "packets.patch").read_text()
        self.assertIn("-        tu_cs_emit_pkt7(cs, CP_BARRIER, 1);", diff)
        self.assertIn("+    cs->reg_to_mem(to, CP_ALWAYS_ON_COUNTER(A6XX));", diff)
        self.assertNotIn("+        tu_cs_emit_pkt7(cs, CP_BARRIER", diff)
