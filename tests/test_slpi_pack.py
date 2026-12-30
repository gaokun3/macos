# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Unit tests for tools/build_slpi_pack.py and deterministic GK3SVFS1 pack invariants."""
from __future__ import annotations

import hashlib
from pathlib import Path
import re
import subprocess as sp
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
import build_slpi_pack as bsp


class TestSlpiPack(unittest.TestCase):
    def test_encode_verify_deterministic_and_sorted(self):
        entries = [
            ("/vendor/etc/sensors/sns_reg_config", b"version=1\n"),
            ("/usr/lib/qcom/adsp/RSCS.bin", b"\x00\x01\x02\x03\x04"),
            ("/persist/sensors/registry/registry/registry", b""),
            ("/vendor/etc/sensors/config/tcs3701.json", b'{"ok":true}\n'),
        ]
        p1 = bsp.encode_pack(entries)
        p2 = bsp.encode_pack(list(reversed(entries)))
        self.assertEqual(p1, p2)
        parsed = bsp.verify_pack(p1)
        self.assertEqual(parsed, dict(entries))

    def test_tamper_and_malformed_rejections(self):
        pack = bsp.encode_pack([("/a/file", b"hello"), ("/b/empty", b"")])
        # Flip one payload byte -> SHA-256 mismatch
        bad = bytearray(pack)
        bad[-1] ^= 0x01
        with self.assertRaises(ValueError):
            bsp.verify_pack(bytes(bad))
        # Truncation
        with self.assertRaises(ValueError):
            bsp.verify_pack(pack[:-1])
        # Duplicate path
        with self.assertRaises(ValueError):
            bsp.encode_pack([("/a/x", b"1"), ("/a/x", b"2")])
        # Unnormalized / CR / traversal paths
        for bad_path in ("relative", "/", "/a/", "/a//b", "/a/../b", "/a/\rb"):
            with self.assertRaises(ValueError):
                bsp.encode_pack([(bad_path, b"x")])

    def test_header_constants_match_python_manifest(self):
        # Ensure C++ header constants match build_slpi_pack.py 1:1.
        hdr = (ROOT / "board/gaokun3/native/GaokunSlpiVfs.h").read_text()
        m_bytes = re.search(r"kPackBytes\s*=\s*(\d+)u;", hdr)
        self.assertIsNotNone(m_bytes)
        self.assertEqual(int(m_bytes.group(1)), bsp.EXPECTED_PACK_BYTES)
        m_sha = re.search(r"kPackSha256\[32\]\s*=\s*\{([^}]+)\};", hdr, re.S)
        self.assertIsNotNone(m_sha)
        cpp_bytes = bytes(int(tok, 16) for tok in re.findall(r"0x([0-9a-fA-F]{2})u", m_sha.group(1)))
        self.assertEqual(cpp_bytes.hex(), bsp.EXPECTED_PACK_SHA256)
        self.assertEqual(len(bsp.SENSOR_FILES), 34)

    def test_build_from_sources_rejects_missing_or_tampered(self):
        with tempfile.TemporaryDirectory() as tmp:
            t = Path(tmp)
            rscs = t / "RSCS.bin"
            rscs.write_bytes(b"wrong")
            sensors = t / "sensors"
            sensors.mkdir()
            with self.assertRaises(ValueError):
                bsp.build_from_sources(rscs, sensors)

    def test_python_pack_mounts_in_cpp_header(self):
        # Cross-validate Python encode_pack() output directly against C++ GaokunSlpiVfs.h Pack::mount().
        pack = bsp.encode_pack([
            ("/persist/sensors/registry/registry/registry", b""),
            ("/sys/devices/soc0/soc_id", b"449\n"),
            ("/usr/lib/qcom/adsp/RSCS.bin", b"\xaa\xbb\xcc"),
            ("/vendor/etc/sensors/config/tcs3701.json", b"{}\n"),
            ("/vendor/etc/sensors/sns_reg_config", b"version=1\n"),
        ])
        with tempfile.TemporaryDirectory() as tmp:
            t = Path(tmp)
            pf = t / "test.pack"
            pf.write_bytes(pack)
            src = t / "check.cpp"
            src.write_text(
                '#include <assert.h>\n#include <stdio.h>\n#include <vector>\n#include "GaokunSlpiVfs.h"\n'
                'int main(int, char **argv) {\n'
                '  FILE *f = fopen(argv[1], "rb"); assert(f);\n'
                '  fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);\n'
                '  std::vector<uint8_t> b((size_t)n); assert(fread(b.data(), 1, (size_t)n, f) == (size_t)n); fclose(f);\n'
                '  gaokun::slpi_vfs::Pack p{}; assert(p.mount(b.data(), (uint32_t)b.size()));\n'
                '  assert(p.count() == 5u);\n'
                '  gaokun::slpi_vfs::Session s{}; s.init(&p);\n'
                '  uint32_t fd = 0; assert(s.open("/vendor\\r/etc\\r/sensors\\r/sns_reg_config\\r", "r", fd) == 0u);\n'
                '  uint8_t buf[16]{}; uint32_t nr = 0, eof = 0;\n'
                '  assert(s.read(fd, buf, 16u, nr, eof) == 0u && nr == 10u && eof == 1u);\n'
                '  assert(memcmp(buf, "version=1\\n", 10) == 0);\n'
                '  assert(s.close(fd) == 0u);\n'
                '  return 0;\n}\n'
            )
            exe = t / "check"
            sp.run(["clang++", "-std=c++17", "-O1", "-Wall", "-Wextra", "-Werror",
                    "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                    "-I", str(ROOT / "board/gaokun3/native"), str(src), "-o", str(exe)], check=True)
            sp.run([str(exe), str(pf)], check=True)


if __name__ == "__main__":
    unittest.main()
