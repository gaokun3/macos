# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Exercise the actual experimental boot condition and the A6XX fixes."""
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
        self.assertNotIn("TU_DEBUG_SYSMEM", diff)
        self.assertNotIn("TU_DEBUG_FLUSHALL", diff)
        self.assertNotIn("TU_DEBUG_SYNCDRAW", diff)

    def test_a6xx_subpass_fence_and_hlsq_fixes(self):
        diff = (TM / "a6xx-fixes.patch").read_text()
        self.assertIn("has_subpass_fence", diff)
        self.assertIn("TU_CMD_FLAG_CACHE_INVALIDATE | TU_CMD_FLAG_WAIT_FOR_IDLE", diff)
        self.assertIn("util_dynarray_append(&cmd->set0_base_points, cs->cur);", diff)
        added = "\n".join(line[1:] for line in diff.splitlines()
                          if line.startswith("+") and not line.startswith("+++"))
        draw_block = added[added.index("   if (reads_attachments && !rp->last_draw_ordered)"):]
        self.assertIn("TU_CMD_FLAG_CACHE_INVALIDATE_GMEM | TU_CMD_FLAG_SUBPASS_SLICE_FENCE", draw_block)
        src = r"""
#include <cassert>
#include <cstdint>
constexpr uint32_t TU_CMD_FLAG_CACHE_INVALIDATE = 1u << 5;
constexpr uint32_t TU_CMD_FLAG_WAIT_FOR_IDLE = 1u << 8;
constexpr uint32_t TU_CMD_FLAG_CACHE_INVALIDATE_GMEM = 1u << 14;
constexpr uint32_t TU_CMD_FLAG_SUBPASS_SLICE_FENCE = 1u << 15;
struct Props { bool has_subpass_fence = false; };
struct Info { Props props{}; };
struct PhysDev { Info *info = nullptr; };
struct Dev { PhysDev *physical_device = nullptr; };
struct Rp { bool last_draw_ordered = false; };
struct Cmd {
    Dev *device = nullptr;
    struct { struct { uint32_t flush_bits = 0; } renderpass_cache; } state;
};
static uint32_t evalDraw(bool has_subpass_fence, bool reads_attachments, bool last_ordered) {
    Info info{{has_subpass_fence}};
    PhysDev phys{&info};
    Dev dev{&phys};
    Cmd c{&dev, {}};
    Cmd *cmd = &c;
    Rp r{last_ordered};
    Rp *rp = &r;
""" + draw_block + r"""
    return cmd->state.renderpass_cache.flush_bits;
}
int main() {
    assert(evalDraw(false, true, false) == (TU_CMD_FLAG_CACHE_INVALIDATE | TU_CMD_FLAG_WAIT_FOR_IDLE));
    assert(evalDraw(false, true, true) == 0);
    assert(evalDraw(false, false, false) == 0);
    assert(evalDraw(false, false, true) == 0);
    assert(evalDraw(true, true, false) == (TU_CMD_FLAG_CACHE_INVALIDATE_GMEM | TU_CMD_FLAG_SUBPASS_SLICE_FENCE));
    assert(evalDraw(true, true, true) == 0);
    assert(evalDraw(true, false, false) == 0);
}
"""
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / "a6xx-guard"
            subprocess.run(["clang++", "-std=c++17", "-O1", "-Wall", "-Wextra", "-Werror",
                            "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                            "-x", "c++", "-", "-o", str(exe)], input=src, text=True, check=True)
            subprocess.run([exe], check=True)
