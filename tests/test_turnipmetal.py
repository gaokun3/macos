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

    def test_a690_color_flush_guards(self):
        # Exercise the actual gate inserted in tu6_draw_common, including the
        # prior draw's feedback flag and each individual Mesa barrier bit.
        diff = (TM / "color-pass.patch").read_text()
        code = "\n".join(line[1:] for line in diff.splitlines()
                         if line.startswith("+") and not line.startswith("+++"))
        self.assertIn("if (!repeat_color)\n      tu_emit_cache_flush_renderpass<CHIP>(cmd);", code)
        entry = code[code.index("      const auto *pass"):code.index("      if (!covered_entry)")]
        gate = code[code.rindex("   const auto *sub"):code.index("   if (!repeat_color)")]
        read = code[code.index("   const bool covered_read"):code.index("   if (reads_attachments && !covered_read)")]
        self.assertIn("if (!covered_entry)\n         TU_CALLX(cmd->device, tu_emit_cache_flush_renderpass)(cmd);", code)
        self.assertIn("if (reads_attachments && !covered_read)", code)
        src = r"""
#include <cassert>
#include <cstdint>
#include <initializer_list>
constexpr unsigned A6XX=6, VK_SAMPLE_COUNT_1_BIT=1, VK_ATTACHMENT_UNUSED=~0u;
constexpr unsigned VK_COMMAND_BUFFER_LEVEL_PRIMARY=0,VK_COMMAND_BUFFER_LEVEL_SECONDARY=1;
constexpr unsigned VK_COMMAND_BUFFER_USAGE_RENDER_PASS_CONTINUE_BIT=2;
struct Sub {
    unsigned color_count=1,samples=1;
    struct {unsigned attachment=~0u;} depth_stencil_attachment;
    bool feedback_loop_color=false,feedback_loop_ds=false,feedback_invalidate=false;
    unsigned resolve_count=0,multiview_mask=0,unresolve_count=0;
    bool resolve_depth_stencil=false,custom_resolve=false;
    struct Resolve {unsigned attachment=VK_ATTACHMENT_UNUSED;} *resolve_attachments=nullptr;
} base;
struct Attachment {unsigned clear_mask=0;bool load=false;};
struct Pass {unsigned subpass_count=1,attachment_count=1;Attachment *attachments=nullptr;};
struct Device {struct {unsigned chip_id=0x06090000;} dev_id;} physical;
struct Command {
    struct Dev {Device *physical_device=&physical;} d;
    Dev *device=&d;
    Pass dynamic_pass{};
    unsigned usage_flags=0,draw_cs=0;
    struct {unsigned level=0;} vk;
    struct {
        struct {unsigned flush_bits=0;} renderpass_cache;
        struct {unsigned drawcall_count=0;} rp;
        struct {unsigned count=0;} pass_blocks;
        bool resuming=false,suspending=false;
        Pass *pass=nullptr;
        Sub *subpass=nullptr;
    } state;
};
struct State {
    unsigned drawcall_count=2;
    bool last_draw_ordered=false,xfb_used=false,has_tess=false;
};
#define TU_DEBUG(flag) (flag)
static bool eligible(unsigned mask,unsigned flush,unsigned child=0) {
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
    if(child){
        if(child!=2)cmd->vk.level=VK_COMMAND_BUFFER_LEVEL_SECONDARY;
        if(child!=3)cmd->usage_flags=VK_COMMAND_BUFFER_USAGE_RENDER_PASS_CONTINUE_BIT;
        if(child!=4)cmd->state.pass=&cmd->dynamic_pass;
    }
""" + gate + r"""
    return repeat_color;
}
static bool fold_entry(unsigned m,unsigned flush,unsigned slots=1,unsigned target=VK_ATTACHMENT_UNUSED) {
    Command c{};auto *cmd=&c;
    bool SYSMEM=!(m&1),FLUSHALL=!(m&2),SYNCDRAW=!(m&4);
    cmd->vk.level=(m>>3)&1;
    physical.dev_id.chip_id=(m&16)?0x06060000:0x06090000;
    auto &d=cmd->dynamic_pass;Pass other{};
    cmd->state.pass=(m&32)?&other:&d;
    cmd->state.resuming=m&64;
    cmd->state.suspending=m&128;
    cmd->state.renderpass_cache.flush_bits=flush;
    cmd->state.rp.drawcall_count=(m>>8)&1;
    cmd->state.pass_blocks.count=(m>>9)&1;
    unsigned commandBufferCount=(m&1024)?2:1;
    d.subpass_count=(m&2048)?2:1;
    d.attachment_count=(m&4096)?2:1;
    Attachment a{};
    d.attachments=(m&8192)?nullptr:&a;
    a.clear_mask=(m>>14)&1;
    a.load=m&32768;
    Sub x{};
    cmd->state.subpass=(m&65536)?nullptr:&x;
    x.color_count=(m&(1u<<17))?2:1;
    x.samples=(m&(1u<<18))?4:1;
    if(m&(1u<<19))x.depth_stencil_attachment.attachment=1;
    // tu_setup_dynamic_render_pass reserves a slot even for no resolve.
    Sub::Resolve slot{target};
    x.resolve_count=slots;
    x.resolve_attachments=m&(1u<<20)?nullptr:&slot;
    x.unresolve_count=(m>>23)&1;
    x.resolve_depth_stencil=m&(1u<<24);
    x.custom_resolve=m&(1u<<25);
    x.multiview_mask=(m>>21)&1;
    x.feedback_invalidate=m&(1u<<22);
""" + entry + r"""
    return covered_entry;
}
static bool fold_read(unsigned m){
    Command c{};auto *cmd=&c;
    unsigned CHIP=(m&1)?7:6;
    physical.dev_id.chip_id=(m&2)?0x06060000:0x06090000;
    bool SYSMEM=!(m&4), FLUSHALL=!(m&8), SYNCDRAW=!(m&16);
    bool repeat_color=m&32;
    unsigned *cs=(m&64)?nullptr:&cmd->draw_cs;
""" + read + r"""
    return covered_read;
}
int main(){
    for(unsigned load:{0u,1u<<15}){
        assert(fold_entry(load,0));
        assert(fold_entry(load,0,0));
        assert(!fold_entry(load,0,2));
        assert(!fold_entry(load,0,1,0));
        assert(!fold_entry(load,0,1,1));
        for(unsigned i=0;i<26;++i)
            assert(fold_entry(load|(1u<<i),0)==(i==15));
        for(unsigned i=0;i<32;++i)assert(!fold_entry(load,1u<<i));
    }
    for(unsigned i=0;i<128;++i)assert(fold_read(i)==(i==0));
    assert(eligible(64,0,1));
    for(unsigned i=2;i<=4;i++)assert(!eligible(64,0,i));
    for(unsigned i=0;i<32;++i)assert(!eligible(64,1u<<i,1));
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
