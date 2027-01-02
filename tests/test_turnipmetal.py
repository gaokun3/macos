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

    def test_only_direct_repeated_color_draws_skip_debug_flush(self):
        # Exercise the actual gate inserted in tu6_draw_common, including the
        # prior draw's feedback flag and each individual Mesa barrier bit.
        diff = (TM / "color-pass.patch").read_text()
        code = "\n".join(line[1:] for line in diff.splitlines()
                         if line.startswith("+") and not line.startswith("+++"))
        self.assertIn("if (!repeat_color)\n      tu_emit_cache_flush_renderpass<CHIP>(cmd);", code)
        gate = code[code.index("   const auto *sub"):code.index("   if (!repeat_color)")]
        src = r"""
#include <cassert>
#include <cstdint>
constexpr unsigned A6XX=6, VK_SAMPLE_COUNT_1_BIT=1, VK_ATTACHMENT_UNUSED=~0u;
struct Sub {
    unsigned color_count=1,samples=1;
    struct {unsigned attachment=~0u;} depth_stencil_attachment;
    bool feedback_loop_color=false,feedback_loop_ds=false,feedback_invalidate=false;
    unsigned resolve_count=0,multiview_mask=0;
} base;
struct Pass {unsigned subpass_count=1;} pass;
struct Device {struct {unsigned chip_id=0x06090000;} dev_id;} physical;
struct Command {
    struct Dev {Device *physical_device=&physical;} d;
    Dev *device=&d;
    struct {
        struct {unsigned flush_bits=0;} renderpass_cache;
        Pass *pass=nullptr;
        Sub *subpass=nullptr;
    } state;
};
struct State {
    unsigned drawcall_count=2;
    bool last_draw_ordered=false,xfb_used=false,has_tess=false;
};
#define TU_DEBUG(flag) (flag)
static bool eligible(unsigned mask,unsigned flush) {
    const unsigned CHIP=(mask&1)?7:6;
    physical.dev_id.chip_id=(mask&2)?0x06060000:0x06090000;
    bool SYSMEM=!(mask&4), FLUSHALL=!(mask&8), SYNCDRAW=!(mask&16);
    const unsigned draw_count=(mask&32)?0:3;
    State state{};
    auto *rp=&state;
    rp->drawcall_count=(mask&64)?1:2;
    bool reads_attachments=mask&128;
    rp->last_draw_ordered=mask&256;
    rp->xfb_used=mask&512;
    rp->has_tess=mask&1024;
    Command c{};
    auto *cmd=&c;
    Pass passObj{};
    Sub subObj{};
    cmd->state.renderpass_cache.flush_bits=flush;
    cmd->state.pass=(mask&2048)?nullptr:&passObj;
    passObj.subpass_count=(mask&4096)?2:1;
    cmd->state.subpass=(mask&8192)?nullptr:&subObj;
    subObj.color_count=(mask&16384)?2:1;
    subObj.samples=(mask&32768)?4:1;
    if(mask&65536)subObj.depth_stencil_attachment.attachment=0;
    subObj.feedback_loop_color=mask&(1u<<17);
    subObj.feedback_loop_ds=mask&(1u<<18);
    subObj.feedback_invalidate=mask&(1u<<19);
    subObj.resolve_count=(mask>>20)&1;
    subObj.multiview_mask=(mask>>21)&1;
""" + gate + r"""
    return repeat_color;
}
int main(){
    assert(eligible(0,0));
    for(unsigned m=1;m<(1u<<22);m++) assert(!eligible(m,0));
    for(unsigned bit=0;bit<32;bit++) assert(!eligible(0,1u<<bit));
}
"""
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / "draw-guard"
            subprocess.run(["clang++", "-std=c++17", "-O1", "-Wall", "-Wextra", "-Werror",
                            "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                            "-x", "c++", "-", "-o", str(exe)], input=src, text=True, check=True)
            subprocess.run([exe], check=True)
