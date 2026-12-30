#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Offline verification for libgaokun_cdsprpc, cdsp-probe, and stage_cdsp_runtime.py."""
from __future__ import annotations

from pathlib import Path
import struct
import subprocess as sp
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
RPC_DIR = ROOT / "tools/cdsp-npu/rpc"
sys.path.insert(0, str(RPC_DIR))
import stage_cdsp_runtime as stager


def make_hexagon_so(flags: int = 0x68, size: int = 256, e_machine: int = 0xA4) -> bytes:
    buf = bytearray(size)
    buf[0:7] = b"\x7fELF\x01\x01\x01"
    struct.pack_into("<HHIIIIIH", buf, 16, 3, e_machine, 1, 0, 52, 0, flags, 52)
    return bytes(buf)


class CdsprpcUserlandTest(unittest.TestCase):
    def test_host_c_suite_under_asan_ubsan(self):
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / "gaokun_cdsprpc_host"
            sp.run(
                [
                    "xcrun", "clang", "-std=c11", "-O1", "-g",
                    "-Wall", "-Wextra", "-Werror",
                    "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                    "-pthread",
                    str(ROOT / "tests/gaokun_cdsprpc_host.c"),
                    "-o", str(exe),
                ],
                check=True,
            )
            out = sp.check_output([str(exe)], text=True)
            self.assertIn("PASS gaokun_cdsprpc_host", out)

    def test_cpp17_header_compatibility(self):
        with tempfile.TemporaryDirectory() as tmp:
            tp = Path(tmp)
            # Standalone C11 + C++17 coexistence with enum GaokunAeeErr (from gaokun_fastrpc_skel.h)
            # and GaokunCdspAbi.h macro/struct contracts in BOTH include orders.
            stub_dir = tp / "stubs"
            stub_dir.mkdir()
            (stub_dir / "skel_enum_stub.h").write_text(
                "enum GaokunAeeErr {\n"
                "    GK_AEE_SUCCESS = 0,\n"
                "    GK_AEE_EFAILED = 1,\n"
                "    GK_AEE_ENOMEMORY = 2,\n"
                "    GK_AEE_EBADPARM = 14,\n"
                "    GK_AEE_EBADSTATE = 15,\n"
                "    GK_AEE_EUNSUPPORTED = 20,\n"
                "    GK_AEE_EBUFFERTOOSMALL = 38,\n"
                "};\n"
            )
            cases = [
                ("rpc_first", '#include "gaokun_cdsprpc_proto.h"\n#include "skel_enum_stub.h"\n#include "libgaokun_cdsprpc.h"\n'),
                ("skel_first", '#include "skel_enum_stub.h"\n#include "gaokun_cdsprpc_proto.h"\n#include "libgaokun_cdsprpc.h"\n'),
            ]
            # Also verify against real repo GaokunCdspAbi.h / gaokun_fastrpc_skel.h when present.
            extra_inc: list[str] = []
            abi_hdr = ROOT / "board/gaokun3/native/GaokunCdspAbi.h"
            skel_hdr = ROOT / "tools/cdsp-npu/dsp/gaokun_fastrpc_skel.h"
            if abi_hdr.is_file():
                extra_inc += ["-I", str(abi_hdr.parent)]
                cases.append(("abi_then_rpc", '#include "GaokunCdspAbi.h"\n#include "libgaokun_cdsprpc.h"\n'))
                cases.append(("rpc_then_abi", '#include "libgaokun_cdsprpc.h"\n#include "GaokunCdspAbi.h"\n'))
            if skel_hdr.is_file():
                extra_inc += ["-I", str(skel_hdr.parent)]
                cases.append(("rpc_then_skel", '#include "libgaokun_cdsprpc.h"\n#include "gaokun_fastrpc_skel.h"\n'))
                cases.append(("skel_then_rpc", '#include "gaokun_fastrpc_skel.h"\n#include "libgaokun_cdsprpc.h"\n'))

            for name, includes in cases:
                body = (
                    includes
                    + "int main(void) {\n"
                    + "    return (int)(sizeof(gaokun_cdsp_info_t) != 64u ||\n"
                    + "                 sizeof(gaokun_cdsp_invoke_req_t) != 400u ||\n"
                    + "                 GAOKUN_CDSP_SESSION_FLAG_UNSIGNED != 1u ||\n"
                    + "                 GAOKUN_CDSP_LISTENER_CLOSED != 2u ||\n"
                    + "                 GAOKUN_CDSP_MMAP_ADD_PAGES != 0x1000u ||\n"
                    + "                 GAOKUN_CDSP_REQ_MMAP_MAX_BYTES != (32u * 1024u * 1024u) ||\n"
                    + "                 GK_RPC_AEE_SUCCESS != 0u);\n"
                    + "}\n"
                )
                for ext, cc, std in (("c", "clang", "-std=c11"), ("cpp", "clang++", "-std=c++17")):
                    src = tp / f"{name}.{ext}"
                    obj = tp / f"{name}_{ext}.o"
                    src.write_text(body)
                    sp.run(
                        [
                            "xcrun", cc, std, "-O1",
                            "-Wall", "-Wextra", "-Werror",
                            "-I", str(RPC_DIR),
                            "-I", str(stub_dir),
                            *extra_inc,
                            "-c", str(src), "-o", str(obj),
                        ],
                        check=True,
                    )
                    self.assertTrue(obj.is_file())

    def test_req_mmap_macro_fallback_with_external_abi_header(self):
        with tempfile.TemporaryDirectory() as tmp:
            tp = Path(tmp)
            # Synthetic GaokunCdspAbi.h mirroring a kernel header that defines
            # GAOKUN_CDSP_REQ_MMAP_ABI_DEFINED and the selector 13/14 structs
            # without defining GAOKUN_CDSP_REQ_MMAP_MAX_BYTES or
            # GAOKUN_CDSP_MMAP_ADD_PAGES.
            syn_dir = tp / "syn_abi"
            syn_dir.mkdir()
            (syn_dir / "GaokunCdspAbi.h").write_text(
                "#ifndef GAOKUN_CDSP_ABI_H\n"
                "#define GAOKUN_CDSP_ABI_H\n"
                "#include <stddef.h>\n"
                "#include <stdint.h>\n"
                "#define GAOKUN_CDSP_REQ_MMAP_ABI_DEFINED 1\n"
                "enum { GaokunCdspMethodReqMmap = 13u, GaokunCdspMethodReqMunmap = 14u };\n"
                "typedef struct __attribute__((packed, aligned(8))) {\n"
                "    uint32_t flags; uint32_t reserved; uint64_t vaddrin; uint64_t size;\n"
                "} gaokun_cdsp_req_mmap_req_t;\n"
                "typedef struct __attribute__((packed, aligned(8))) {\n"
                "    uint64_t vaddrout; uint64_t mapped_size; int32_t dsp_retval; uint32_t reserved;\n"
                "} gaokun_cdsp_req_mmap_resp_t;\n"
                "typedef struct __attribute__((packed, aligned(8))) {\n"
                "    uint64_t vaddrout; uint64_t size; uint64_t reserved;\n"
                "} gaokun_cdsp_req_munmap_req_t;\n"
                "typedef struct __attribute__((packed, aligned(8))) {\n"
                "    int32_t dsp_retval; uint32_t reserved;\n"
                "} gaokun_cdsp_req_munmap_resp_t;\n"
                "#undef GAOKUN_CDSP_ABI_H\n"
                "#endif\n"
            )
            exe_syn = tp / "gaokun_cdsprpc_host_syn"
            sp.run(
                [
                    "xcrun", "clang", "-std=c11", "-O1", "-g",
                    "-Wall", "-Wextra", "-Werror",
                    "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                    "-pthread",
                    "-I", str(syn_dir),
                    str(ROOT / "tests/gaokun_cdsprpc_host.c"),
                    "-o", str(exe_syn),
                ],
                check=True,
            )
            out_syn = sp.check_output([str(exe_syn)], text=True)
            self.assertIn("PASS gaokun_cdsprpc_host", out_syn)

            abi_hdr = ROOT / "board/gaokun3/native/GaokunCdspAbi.h"
            if abi_hdr.is_file():
                exe_real = tp / "gaokun_cdsprpc_host_real_abi"
                sp.run(
                    [
                        "xcrun", "clang", "-std=c11", "-O1", "-g",
                        "-Wall", "-Wextra", "-Werror",
                        "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                        "-pthread",
                        "-I", str(abi_hdr.parent),
                        str(ROOT / "tests/gaokun_cdsprpc_host.c"),
                        "-o", str(exe_real),
                    ],
                    check=True,
                )
                out_real = sp.check_output([str(exe_real)], text=True)
                self.assertIn("PASS gaokun_cdsprpc_host", out_real)

    def test_macos_cdsp_probe_build_and_cli(self):
        if sys.platform != "darwin":
            self.skipTest("macOS IOKit/IOSurface CLI build check requires Darwin")
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / "cdsp-probe"
            sp.run(
                [
                    "xcrun", "clang", "-std=c11", "-O2",
                    "-Wall", "-Wextra", "-Werror",
                    "-I", str(RPC_DIR),
                    str(RPC_DIR / "gaokun_apps_std_vfs.c"),
                    str(RPC_DIR / "libgaokun_cdsprpc.c"),
                    str(RPC_DIR / "cdsp_probe.c"),
                    "-framework", "IOKit",
                    "-framework", "CoreFoundation",
                    "-framework", "IOSurface",
                    "-o", str(exe),
                ],
                check=True,
            )
            r_help = sp.run([str(exe), "--help"], capture_output=True, text=True)
            self.assertEqual(r_help.returncode, 0)
            self.assertIn("--iosurface-roundtrip", r_help.stderr)
            r_bad = sp.run([str(exe), "--bytes", "0"], capture_output=True, text=True)
            self.assertEqual(r_bad.returncode, 2)

    def test_stage_cdsp_runtime_validation_and_staging(self):
        with tempfile.TemporaryDirectory() as tmp:
            tp = Path(tmp)
            src = tp / "src_cdsp"
            dst = tp / "staged_cdsp"
            src.mkdir()

            shell = make_hexagon_so(flags=0x68, size=1024)
            libcpp = make_hexagon_so(flags=0x68, size=512)
            skel = make_hexagon_so(flags=0x68, size=768)
            (src / "fastrpc_shell_unsigned_3").write_bytes(shell)
            (src / "libc++.so.1").write_bytes(libcpp)
            extra = tp / "libgaokun_htp_v68_skel.so"
            extra.write_bytes(skel)

            # Dry run validates without creating dest
            dry = stager.stage_runtime(src, dst, extra_skels=(extra,), dry_run=True)
            self.assertEqual(len(dry), 3)
            self.assertFalse(dst.exists())

            # Real staging + verify
            staged = stager.stage_runtime(src, dst, extra_skels=(extra,))
            self.assertEqual(len(staged), 3)
            verified = stager.verify_staged(dst)
            self.assertEqual(len(verified), 3)
            self.assertEqual((dst / "fastrpc_shell_unsigned_3").read_bytes(), shell)
            self.assertEqual((dst / "libgaokun_htp_v68_skel.so").read_bytes(), skel)

            # Reject symlinks, wrong arch, non-v68 shell flags, oversized shell
            sym_src = tp / "sym_src"
            sym_src.mkdir()
            (sym_src / "fastrpc_shell_unsigned_3").symlink_to(src / "fastrpc_shell_unsigned_3")
            with self.assertRaises(ValueError):
                stager.stage_runtime(sym_src, tp / "out_sym")

            bad_flags = tp / "bad_flags"
            bad_flags.mkdir()
            (bad_flags / "fastrpc_shell_unsigned_3").write_bytes(make_hexagon_so(flags=0x66))
            with self.assertRaises(ValueError):
                stager.stage_runtime(bad_flags, tp / "out_flags")

            bad_arch = tp / "bad_arch"
            bad_arch.mkdir()
            (bad_arch / "fastrpc_shell_unsigned_3").write_bytes(make_hexagon_so(e_machine=0xB7))
            with self.assertRaises(ValueError):
                stager.stage_runtime(bad_arch, tp / "out_arch")


if __name__ == "__main__":
    unittest.main()
