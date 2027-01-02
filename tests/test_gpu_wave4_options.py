# SPDX-License-Identifier: BSD-2-Clause-Patent
import sys
import unittest
import tempfile
import subprocess
from pathlib import Path
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools/_lib"))
import device_package as dp

BASE = "gaokun-nm=6 gpu-ttbr=2"


class TestGpuWave4Options(unittest.TestCase):
    def test_profiles_require_both_boot_argument_and_telemetry(self):
        with tempfile.TemporaryDirectory() as folder:
            kernel = Path(folder) / "gpu"
            for knob, marker in ((dp.GPU_PREEMPT, "GaokunPreemptActive"),
                                 (dp.GPU_RESET, "GaokunGpuResetMode"),
                                 (dp.GPU_PM, "GaokunGpuSleepMode")):
                opt = {knob: "1"}
                for partial in (knob, marker):
                    kernel.write_bytes(partial.encode() + b"\0")
                    with self.assertRaises(ValueError):
                        dp.validate_gpu_options(opt, kernel)
                kernel.write_bytes((knob + "\0" + marker + "\0").encode())
                dp.validate_gpu_options(opt, kernel)

    def test_priority_pool_is_in_the_entry_build(self):
        root = Path(__file__).resolve().parents[1]
        code = (root / "board/gaokun3/package/GaokunEntry.cpp").read_text()
        part = code.split("size_t commandSize = commandBytes;", 1)[1].split("if (!heap.take", 1)[0]
        self.assertIn("priority::bytes", part)
        self.assertIn("#if GK3_DEVICE", part)
        self.assertNotIn("#if GK3_MAIN", part)

    def test_resume_requires_confirmed_stop(self):
        import platform_a690 as platform
        if not (platform.KIT / "AdrenoHfi.c").is_file():
            self.skipTest("pinned Adreno kit unavailable")
        root = Path(__file__).resolve().parents[1]
        with tempfile.TemporaryDirectory() as folder:
            gen = Path(folder)
            platform.port(gen)
            test = gen / "gmu-test"
            subprocess.run(["clang", "-std=c11", "-Wall", "-Wextra", "-Werror",
                            "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                            "-I", gen, "-I", platform.KIT, gen / "A690Gmu.c",
                            *sorted(platform.KIT.glob("Adreno*.c")),
                            root / "tests/gaokun_gmu_resume.c", "-o", test], check=True)
            subprocess.run([test, root / "firmware/a660_gmu.bin"], check=True)

    def test_recovery_preflight_stops_on_first_failure(self):
        root = Path(__file__).resolve().parents[1]
        src = (root / "gpu/native/GaokunStart.cpp").read_text()
        observe = src[src.index("struct Observation {"):src.index("// The upstream programming primitive")]
        flight = src[src.index("static bool resumePreflight"):src.index("bool restartGmu(Device &d) {")]
        harness = r"""
#include <cassert>
#include <cstring>
enum class Step {Gmu,Other};
struct Device {
    bool claimed=true,poisoned=false;
    struct {void *cookie;int (*healthy)(void *);} owner{};
    struct {int io;} lease{};
    struct {int state,ctx,report;} bank[2]{};
    Step step=Step::Gmu;
    int detail=0;
    struct {struct {int completed=1;} startup;} gmu;
    struct {int gx_on=0;} gx;
};
static int calls,checks,failCheck,failBank;
static int testHealth(void *) {return (++checks==failCheck)?35:0;}
static int health(Device &d) {return !d.claimed || d.poisoned || d.owner.healthy(d.owner.cookie);}
static int ArmSmmu4KObserveStreams(int*,int*,int*,int*) {return calls++==failBank?7:0;}
static const char *name;
static int code,slot;
static void gaokun_gpu_log(const char *,const char *s,int rc,int bank,unsigned,int) {
    assert(!name);name=s;code=rc;slot=bank;
}
""" + observe + flight + r"""
int main(){
    for(unsigned i=0;i<=10;i++) {
        calls=checks=0;name=nullptr;failCheck=failBank=-1;
        Device d{};d.owner.healthy=testHealth;
        if(i==1)d.claimed=false;
        if(i==2)d.poisoned=true;
        if(i==3)failCheck=1;
        if(i==4)d.step=Step::Other;
        if(i==5)d.gmu.startup.completed=0;
        if(i==6)d.gx.gx_on=1;
        if(i==7 || i==8)failCheck=int(i)-5;
        if(i>=9)failBank=int(i)-9;
        bool ok=resumePreflight(d);
        assert(ok==(i==0));
        if(!i){assert(!name && checks==3 && calls==2);continue;}
        const char *expected[]={"","unclaimed","poisoned","platform","step",
              "startup","gx-on","bank-health","bank-health","smmu","smmu"};
        assert(name && !strcmp(name,expected[i]));
        assert(code==(i==3?35:i>=9?7:i>=7?-10:0));
        assert(slot==(i<7?-1:int(i-7)%2));
        assert(checks==(i<3?0:i<7?1:2+slot));
        assert(calls==(i<7?0:slot+(i>=9)));
    }
}
"""
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / "resume"
            subprocess.run(["clang++", "-std=c++17", "-Wall", "-Werror",
                            "-fsanitize=address,undefined", "-x", "c++", "-", "-o", exe],
                           input=harness, text=True, check=True)
            subprocess.run([exe], check=True)

    def test_gx_reset_pulse(self):
        root = Path(__file__).resolve().parents[1]
        src = (root / "gpu/native/GaokunPower.inc").read_text()
        # Exercise the actual reset sequence with a posted-write model.
        block = src.split("if(hung) {", 2)[2].split("// RPMh stop", 1)[0]
        self.assertNotIn("put(gx,0x43,0)", src.split("static bool up(", 1)[1])
        harness = r"""
#include <cassert>
#include <cstdint>
struct Ring { bool busHalt(bool hard,unsigned) {assert(hard);return false;} } r;
struct State {Ring *ring;} s{&r};
unsigned gmu=2, Step=0, fault=0, reason=0, held=0, cp=0;
struct Io {
    void *cookie=nullptr;
    int (*read32)(void *,unsigned,uint32_t *)=[](void *, unsigned off,uint32_t *v) {
        assert(off==0x43*4);
        *v=fault==8 ? 0xffffffffU : (held^1U);
        return int(++Step==fault);
    };
    int (*barrier)(void *)=[](void *) { return int(fault==7); };
} gx;
bool fail(unsigned v){reason=v;return false;}
bool put(const Io &device,unsigned reg,unsigned v) {
    assert(&device==&gx);
    if(++Step==fault)return false;
    if(reg==0x43){assert(v==(Step==1));held=v;}
    else {assert(!held && reg==0x808 && v==3);cp=v;}
    return true;
}
void IODelay(int v){assert(v==(held?101:1));}
bool poll(unsigned d,unsigned reg,unsigned mask,unsigned v) {
    assert(cp==3 && !held && d==gmu && reg==0x5000 && mask==1 && v==1);
    return ++Step!=fault;
}
bool pulse(){ {
""" + block + r"""
    return true;
}
int main() {
    for(unsigned f=0;f<=8;f++) {
        Step=reason=held=cp=0;fault=f;
        bool ok=pulse();
        assert(ok==(f==0 || f==8));
        if(ok)assert(!held && cp==3 && Step==6);
        else assert(reason!=0);
    }
}
"""
        with tempfile.TemporaryDirectory() as folder:
            binary = Path(folder) / "reset"
            subprocess.run(["clang++", "-std=c++17", "-fsanitize=address,undefined",
                            "-x", "c++", "-", "-o", binary], input=harness, text=True, check=True)
            subprocess.run([binary], check=True)

    def test_preempt_requires_explicit_ifpc_off(self):
        with mock.patch.object(dp.release_os, "ACTIVE", True):
            # Omitted gk-ifpc -> rejected (default IFPC is 1)
            with self.assertRaises(ValueError):
                dp.options(f"{BASE} gk-preempt=1")
            # gk-ifpc=1 -> rejected
            with self.assertRaises(ValueError):
                dp.options(f"{BASE} gk-ifpc=1 gk-preempt=1")
            # gk-ifpc=0 -> accepted
            vals = dp.options(f"{BASE} gk-ifpc=0 gk-preempt=1")
            self.assertEqual(vals["gk-preempt"], "1")
            self.assertEqual(vals["gk-ifpc"], "0")

    def test_reset_and_pm_options_and_mutual_exclusion(self):
        with mock.patch.object(dp.release_os, "ACTIVE", True):
            for opt in ("gk-rst=1", "gk-rst=2", "gk-pm=1", "gk-pm=2"):
                with self.assertRaises(ValueError):
                    dp.options(f"{BASE} {opt}")
                with self.assertRaises(ValueError):
                    dp.options(f"{BASE} gk-ifpc=1 {opt}")
                with self.assertRaises(ValueError):
                    dp.options(f"{BASE} gk-ifpc=0 gk-preempt=1 {opt}")
                vals = dp.options(f"{BASE} gk-ifpc=0 {opt}")
                k, v = opt.split("=")
                self.assertEqual(vals[k], v)
            # Combined gk-rst + gk-pm with gk-ifpc=0 allowed
            vals = dp.options(f"{BASE} gk-ifpc=0 gk-rst=2 gk-pm=2")
            self.assertEqual((vals["gk-rst"], vals["gk-pm"]), ("2", "2"))


if __name__ == "__main__":
    unittest.main()
