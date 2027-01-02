# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Exercise two-job publication without network access or Apple content."""
import sys
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools/_lib"))
import remote_release as remote


class TestRemoteRelease(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.folder = Path(tmp.name)
        self.part = self.folder / (remote.PART + "aa")
        self.part.write_bytes(b"synthetic")
        sha = remote.digest(self.part.read_bytes())
        self.manifest = self.folder / remote.MANIFEST
        self.manifest.write_text(f"{sha}  Shared.raw.zst\n{sha}  {self.part.name}\n")
        self.expected = remote.receipt(self.folder)
        self.files = {p.name: p.read_bytes() for p in self.folder.iterdir()}
        self.release = self.folder / "esp"
        self.release.mkdir()
        for name, data in (("SHA256SUMS", b"checksums"), ("BUILD-INFO.txt", b"run=1")):
            (self.release / name).write_bytes(data)
            self.files[name] = data

    def read(self, cmd):
        if cmd[1] == "lsjson":
            import json
            return json.dumps([{"Name": n, "Size": len(d)} for n, d in self.files.items()])
        self.assertEqual(cmd[1], "cat")
        return self.files[cmd[2].split("/")[-1]]

    def test_incomplete_or_mixed_run_never_publishes(self):
        for key, data in ((self.part.name, None), (self.part.name, b"short"),
                          (remote.PART + "ab", b"extra"), (remote.MANIFEST, b"other run"),
                          ("SHA256SUMS", b"other"), ("BUILD-INFO.txt", None), ("READY", b"stale")):
            with self.subTest(key=key), patch.dict(self.files), \
                    patch.object(remote.subprocess, "check_output", self.read), \
                    patch.object(remote.subprocess, "run") as write:
                if data is None:
                    del self.files[key]
                else:
                    self.files[key] = data
                with self.assertRaises(ValueError):
                    remote.verify("test:", self.expected, self.release)
                write.assert_not_called()

    def test_last_upload_pairs_both_manifests(self):
        def push(cmd, *, input, check):
            self.assertEqual(cmd, ["rclone", "rcat", "test:/READY"])
            self.assertTrue(check)
            self.files["READY"] = input
        with patch.object(remote.subprocess, "check_output", self.read), \
                patch.object(remote.subprocess, "run", push):
            remote.verify("test:", self.expected)
            self.assertNotIn("READY", self.files)
            remote.verify("test:", self.expected, self.release)
            self.assertEqual(self.files["READY"].decode().splitlines(),
                             [f"{remote.digest(self.files[n])}  {n}"
                              for n in ("SHA256SUMS", remote.MANIFEST)])
