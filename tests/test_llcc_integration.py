# SPDX-License-Identifier: BSD-2-Clause-Patent
import os
import pathlib
import platform
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

ROOT = pathlib.Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools/_lib"))
import device_package as pkg  # noqa: E402

UBWC = (ROOT / "board/gaokun3/configs/rework-daily.args").read_text().strip()


def _strip_line_comments(text):
    return "\n".join(line.split("//", 1)[0] for line in text.splitlines())


class TestLlccIntegration(unittest.TestCase):
    def test_daily_args_unchanged_and_staged_options(self):
        self.assertNotIn("gk-llcc", UBWC)
        self.assertNotIn("gk-llcc", pkg.effective(UBWC))
        for val in ("0", "1", "2", "3"):
            self.assertEqual(pkg.effective(f"{UBWC} gk-llcc={val}")["gk-llcc"], val)
        for bad in ("gk-llcc=4", "gk-llcc=01", "gk-llcc=yes", "gk-llcc=1 gk-llcc=2"):
            with self.assertRaises(ValueError):
                pkg.options(bad)

    def test_kernel_marker_gates_and_build_wiring(self):
        kernel = mock.Mock()
        kernel.read_bytes.return_value = b"gk-llcc\0"
        with self.assertRaises(ValueError):
            pkg.validate_gpu_options(pkg.effective("gk-llcc=1"), kernel)
        kernel.read_bytes.return_value = b"gaokun_llcc\0"
        with self.assertRaises(ValueError):
            pkg.validate_gpu_options(pkg.effective("gk-llcc=2"), kernel)
        kernel.read_bytes.return_value = b"gk-llcc\0gaokun_llcc\0"
        for mode in ("0", "1", "2", "3"):
            pkg.validate_gpu_options(pkg.effective(f"gk-llcc={mode}"), kernel)

        install_py = ROOT / "tools/_lib/device_install.py"
        if install_py.is_file():
            install_src = install_py.read_text()
            self.assertIn("if LLCC in effective(flags):", install_src)
            self.assertIn('b"gk-llcc\\0"', install_src)
            self.assertIn('b"gaokun_llcc\\0"', install_src)

        kb_src = (ROOT / "tools/_lib/kernel_board.py").read_text()
        self.assertIn('"GaokunLlccSysctl.c"', kb_src)

        dev_src = (ROOT / "tools/_lib/device.py").read_text()
        self.assertIn('compile_obj(SOURCE / "GaokunLlcc.cpp")', dev_src)
        self.assertIn('compile_obj(SOURCE / "GaokunLlccSysctl.c")', dev_src)

    def test_safety_invariants_no_edac_no_act_clear_ro_sysctl(self):
        hdr = (ROOT / "board/gaokun3/native/GaokunLlcc.h").read_text()
        cpp = (ROOT / "board/gaokun3/native/GaokunLlcc.cpp").read_text()
        sys_c = (ROOT / "board/gaokun3/native/GaokunLlccSysctl.c").read_text()
        launch = (ROOT / "gpu/native/GaokunLaunch.cpp").read_text()
        session = (ROOT / "board/gaokun3/native/GaokunSession.cpp").read_text()

        # Zero EDAC register offsets, zero v4.1+ ACT_CLEAR, zero sleep/slumber hooks.
        for name, text in (("GaokunLlcc.h", hdr), ("GaokunLlcc.cpp", cpp)):
            code = _strip_line_comments(text)
            for forbidden in ("0x22000", "0x42000", "ACT_CLEAR", "act_clear", "PREPARE_SLUMBER"):
                self.assertNotIn(forbidden, code, f"{name} unexpectedly references {forbidden}")

        # Exact Linux A690 GBIF CX values and [29:25] preservation.
        self.assertIn("0x00007d00u", hdr)
        self.assertIn("0x00003100u", hdr)
        self.assertIn("0x01ffffffu", hdr)
        self.assertIn("0x00c6318cu", hdr)
        self.assertIn("0x09200000u", hdr)
        self.assertIn("0x09600000u", hdr)
        self.assertIn("0x3000cu", hdr)
        self.assertIn("0x30000u", hdr)

        # Kernel RW bus uses non-cached device memory, checks whitelists, and unmaps RAII.
        self.assertIn("gaokun::ReadBus", cpp)
        self.assertIn("isAllowedLlccRoPage", cpp)
        self.assertIn("isAllowedLlccRwPage", cpp)
        self.assertIn("isAllowedLlccRwWriteOffset", cpp)
        self.assertIn("window->release()", cpp)
        self.assertIn("isSliceVerifiedActive(gLlccData, kScidGpu)", cpp)
        self.assertIn("FailStep::PostVerify", hdr)
        self.assertIn("FailStep::PreStatus", hdr)
        self.assertIn("post=unknown", hdr)

        # Sysctl is strictly read-only.
        self.assertIn("CTLFLAG_RD | CTLFLAG_LOCKED", sys_c)
        self.assertNotIn("CTLFLAG_WR", sys_c)
        self.assertIn("if (req->newptr) return EPERM;", sys_c)
        self.assertIn("gaokun_llcc", sys_c)

        # GPU write hook restricts writes to 0x3c01 / 0x3c02 only and hooks cold + IFPC.
        self.assertIn("(reg != 0x3c01u && reg != 0x3c02u)", launch)
        self.assertIn("gaokun_llcc_gpu_cold(readRegRaw, writeRegRaw, &p);", launch)
        self.assertIn("gaokun_llcc_gpu_ifpc(readRegRaw, &p, gxOff);", launch)
        self.assertIn("gaokun_llcc_start();", session)

    def test_default_cpu_mmu_and_kill_switch_real_cpp(self):
        hdr = (ROOT / "board/gaokun3/native/GaokunLlcc.h").read_text()
        cpp = (ROOT / "board/gaokun3/native/GaokunLlcc.cpp").read_text()
        self.assertIn("kDefaultMode  = kModeCpuMmu", hdr)
        self.assertIn("resolveMode(hasArg, raw)", cpp)
        self.assertIn("modeLogLabel(cfg)", cpp)

        # Compile and run the real GaokunLlcc.cpp under ASan/UBSan across all 3 cases:
        #   1) omitted gk-llcc  -> mode=1, CPU/MMU slices active, 0 GPU writes, "default-on (CPU/MMU)"
        #   2) explicit gk-llcc=1 -> mode=1, "explicit (gk-llcc=1)"
        #   3) explicit gk-llcc=0 -> mode=0, 0 LLCC/GPU maps/reads/writes, "disabled (gk-llcc=0)"
        with tempfile.TemporaryDirectory() as td:
            tdp = pathlib.Path(td)
            (tdp / "IOKit").mkdir()
            (tdp / "pexpert").mkdir()
            (tdp / "IOKit/IOLib.h").write_text(
                "#pragma once\n"
                "#include <stdarg.h>\n"
                "#include <stdint.h>\n"
                "extern void IOLog(const char *fmt, ...);\n"
                "extern void IODelay(uint32_t us);\n"
                "extern void IOSleep(uint32_t ms);\n"
            )
            (tdp / "pexpert/pexpert.h").write_text(
                "#pragma once\n"
                "#include <stddef.h>\n"
                "extern int PE_parse_boot_argn(const char *arg, void *val, int max);\n"
            )
            (tdp / "IOKit/IODeviceMemory.h").write_text(
                "#pragma once\n"
                "#include <stdint.h>\n"
                "enum { kIOMapAnywhere = 0x1, kIOMapReadOnly = 0x2, kIOMapInhibitCache = 0x400, kIOMapCacheMask = 0x700 };\n"
                "struct IOMemoryMap {\n"
                "    uintptr_t va; uint32_t pa; uint32_t len; uint32_t opts;\n"
                "    uintptr_t getVirtualAddress() const { return va; }\n"
                "    uint32_t getPhysicalAddress() const { return pa; }\n"
                "    uint32_t getLength() const { return len; }\n"
                "    uint32_t getMapOptions() const { return opts; }\n"
                "    void release();\n"
                "};\n"
                "struct IODeviceMemory {\n"
                "    uint32_t pa; uint32_t len;\n"
                "    static IODeviceMemory *withRange(uint32_t p, uint32_t l);\n"
                "    IOMemoryMap *map(uint32_t opts);\n"
                "    void release();\n"
                "};\n"
            )
            (tdp / "IOKit/IOMemoryDescriptor.h").write_text("#pragma once\n")
            harness = tdp / "harness.cpp"
            harness.write_text(
                '#include <assert.h>\n'
                '#include <stdarg.h>\n'
                '#include <stdint.h>\n'
                '#include <stdio.h>\n'
                '#include <stdlib.h>\n'
                '#include <string.h>\n'
                '#include <IOKit/IODeviceMemory.h>\n'
                '#include <IOKit/IOLib.h>\n'
                '#include <pexpert/pexpert.h>\n'
                'extern "C" {\n'
                'uint32_t gaokun_llcc_mode(void);\n'
                'void gaokun_llcc_start(void);\n'
                'void gaokun_llcc_gpu_cold(int (*)(void *, uint32_t, uint32_t *), int (*)(void *, uint32_t, uint32_t), void *);\n'
                'void gaokun_llcc_gpu_ifpc(int (*)(void *, uint32_t, uint32_t *), void *, uint32_t);\n'
                'int gaokun_llcc_read(char *, size_t);\n'
                'int gaokun_llcc_sysctl_anchor(void) { return 0; }\n'
                '}\n'
                'static bool gHasArg = false;\n'
                'static uint32_t gArgVal = 0u;\n'
                'static unsigned gRoMaps = 0u, gRwMaps = 0u, gGpuReads = 0u, gGpuWrites = 0u;\n'
                'static char gLog[4096]{};\n'
                'static uint32_t gHwInfoPage[1024]{};\n'
                'static uint32_t gStatus0Page[1024]{};\n'
                'static uint32_t gAttrPage[1024]{};\n'
                'static uint32_t gSlicePages[32][1024]{};\n'
                'static void initHw() {\n'
                '    memset(gHwInfoPage, 0, sizeof(gHwInfoPage));\n'
                '    memset(gStatus0Page, 0, sizeof(gStatus0Page));\n'
                '    memset(gAttrPage, 0, sizeof(gAttrPage));\n'
                '    gHwInfoPage[0] = 0x02010000u;\n'
                '    gStatus0Page[0x00cu / 4u] = 0x804004c1u;\n'
                '    gAttrPage[0x0f04u / 4u] = 0xffffffffu;\n'
                '    for (unsigned s = 0; s < 32; ++s) { memset(gSlicePages[s], 0, sizeof(gSlicePages[s])); gSlicePages[s][1] = 2u; }\n'
                '}\n'
                'static void commitActCtrl(uint32_t pagePa, uint32_t opts) {\n'
                '    if ((opts & kIOMapReadOnly) == 0u && pagePa >= 0x09600000u && pagePa < 0x09620000u) {\n'
                '        unsigned sid = (pagePa - 0x09600000u) / 0x1000u;\n'
                '        if (gSlicePages[sid][0] == 2u) gSlicePages[sid][1] = 1u;\n'
                '    }\n'
                '}\n'
                'void IOLog(const char *fmt, ...) {\n'
                '    va_list ap; va_start(ap, fmt);\n'
                '    size_t len = strlen(gLog);\n'
                '    if (len + 1 < sizeof(gLog)) vsnprintf(gLog + len, sizeof(gLog) - len, fmt, ap);\n'
                '    va_end(ap);\n'
                '}\n'
                'void IODelay(uint32_t) {}\n'
                'void IOSleep(uint32_t) {}\n'
                'int PE_parse_boot_argn(const char *arg, void *val, int max) {\n'
                '    if (strcmp(arg, "gk-llcc") != 0 || !gHasArg || max < 4) return 0;\n'
                '    memcpy(val, &gArgVal, sizeof(uint32_t));\n'
                '    return 1;\n'
                '}\n'
                'void IOMemoryMap::release() { commitActCtrl(pa, opts); delete this; }\n'
                'IODeviceMemory *IODeviceMemory::withRange(uint32_t p, uint32_t l) { return new IODeviceMemory{p, l}; }\n'
                'IOMemoryMap *IODeviceMemory::map(uint32_t opts) {\n'
                '    if (opts & kIOMapReadOnly) ++gRoMaps; else ++gRwMaps;\n'
                '    uintptr_t va = 0;\n'
                '    if (pa == 0x09630000u) va = reinterpret_cast<uintptr_t>(gHwInfoPage);\n'
                '    else if (pa == 0x09230000u) va = reinterpret_cast<uintptr_t>(gStatus0Page);\n'
                '    else if (pa == 0x09621000u) va = reinterpret_cast<uintptr_t>(gAttrPage);\n'
                '    else if (pa >= 0x09600000u && pa < 0x09620000u) va = reinterpret_cast<uintptr_t>(gSlicePages[(pa - 0x09600000u) / 0x1000u]);\n'
                '    return new IOMemoryMap{va, pa, len, opts};\n'
                '}\n'
                'void IODeviceMemory::release() { delete this; }\n'
                'static int gpuRead(void *, uint32_t reg, uint32_t *val) { ++gGpuReads; *val = (reg == 0x0e3au) ? 0x10200e1u : 0u; return 0; }\n'
                'static int gpuWrite(void *, uint32_t, uint32_t) { ++gGpuWrites; return 0; }\n'
                'int main(int argc, char **argv) {\n'
                '    assert(argc == 2);\n'
                '    initHw();\n'
                '    const char *scenario = argv[1];\n'
                '    if (strcmp(scenario, "default") == 0) { gHasArg = false; }\n'
                '    else if (strcmp(scenario, "explicit1") == 0) { gHasArg = true; gArgVal = 1u; }\n'
                '    else if (strcmp(scenario, "kill0") == 0) { gHasArg = true; gArgVal = 0u; }\n'
                '    else { return 2; }\n'
                '    gaokun_llcc_start();\n'
                '    gaokun_llcc_gpu_cold(gpuRead, gpuWrite, nullptr);\n'
                '    gaokun_llcc_gpu_ifpc(gpuRead, nullptr, 1u);\n'
                '    char buf[1024]{};\n'
                '    assert(gaokun_llcc_read(buf, sizeof(buf)) > 0);\n'
                '    if (strcmp(scenario, "kill0") == 0) {\n'
                '        assert(gaokun_llcc_mode() == 0u);\n'
                '        assert(gRoMaps == 0u && gRwMaps == 0u && gGpuReads == 0u && gGpuWrites == 0u);\n'
                '        assert(strstr(gLog, "GaokunLlcc: disabled (gk-llcc=0) mode=0") != nullptr);\n'
                '        assert(strstr(buf, "mode=0 (off;") != nullptr);\n'
                '    } else {\n'
                '        assert(gaokun_llcc_mode() == 1u);\n'
                '        assert(gRoMaps > 0u && gRwMaps > 0u && gGpuWrites == 0u);\n'
                '        assert(strstr(buf, "mode=1 llcc=ok(") != nullptr);\n'
                '        assert(strstr(buf, "act=0x80002022 err=0)") != nullptr);\n'
                '        assert(strstr(buf, "gpu=ro(") != nullptr);\n'
                '        const char *want = strcmp(scenario, "default") == 0\n'
                '            ? "GaokunLlcc: default-on (CPU/MMU) mode=1"\n'
                '            : "GaokunLlcc: explicit (gk-llcc=1) mode=1";\n'
                '        assert(strstr(gLog, want) != nullptr);\n'
                '    }\n'
                '    printf("PASS %s\\n", scenario);\n'
                '    return 0;\n'
                '}\n'
            )
            exe = tdp / "llcc_cpp_host"
            native = ROOT / "board/gaokun3/native"
            driver = native / "GaokunLlcc.cpp"
            if platform.machine().lower() not in ("arm64", "aarch64"):
                # Keep the quoted ReadBus include next to the temporary driver.
                # Changing the include path alone would pick up the original header.
                driver = tdp / driver.name
                driver.write_text((native / driver.name).read_text().replace(
                    '__asm__ volatile("dsb sy" ::: "memory");',
                    '__atomic_thread_fence(__ATOMIC_SEQ_CST);',
                ))
                (tdp / "GaokunReadBus.h").write_text((native / "GaokunReadBus.h").read_text().replace(
                    '__asm__ volatile("dsb ld" ::: "memory");',
                    '__atomic_thread_fence(__ATOMIC_ACQUIRE);',
                ))
            subprocess.run(
                [
                    "clang++", "-std=c++20", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                    "-fsanitize=address,undefined",
                    "-I", str(tdp),
                    "-I", str(ROOT / "board/gaokun3/native"),
                    str(driver),
                    str(harness),
                    "-o", str(exe),
                ],
                check=True,
            )
            for scenario in ("default", "explicit1", "kill0"):
                res = subprocess.run([str(exe), scenario], check=True, capture_output=True, text=True)
                self.assertIn(f"PASS {scenario}", res.stdout)

    def test_host_asan_ubsan_suite(self):
        with tempfile.TemporaryDirectory() as td:
            exe = os.path.join(td, "gaokun_llcc_host")
            subprocess.run(
                [
                    "clang++", "-std=c++20", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                    "-fsanitize=address,undefined",
                    str(ROOT / "tests/gaokun_llcc_host.cpp"), "-o", exe,
                ],
                check=True,
            )
            res = subprocess.run([exe], check=True, capture_output=True, text=True)
            self.assertIn("PASS gaokun_llcc_host", res.stdout)


if __name__ == "__main__":
    unittest.main()
