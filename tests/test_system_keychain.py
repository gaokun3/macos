# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Offline tests for the isolated D39 system Keychain build."""
from contextlib import redirect_stderr
from io import StringIO
import os
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import call, patch

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
import build_kernel
import gaokun_aks as aks


class KeychainBuild(unittest.TestCase):
    def build(self, *args):
        with patch.object(sys, "argv", ["build_kernel.py", "--skip-wifi", *args]), \
                patch.object(build_kernel, "_run_lib") as run:
            build_kernel.main()
            return run.call_args_list

    @patch.dict(os.environ, GK3_OS="26C62")
    def test_separate_candidate(self):
        self.assertEqual(self.build(), [call("device.py"), call("device_package.py")])
        self.assertEqual(self.build("--system-keychain"),
                         [call("device.py", "--system-keychain")])

    def test_reject_incompatible_profiles(self):
        with redirect_stderr(StringIO()):
            for args in (("--package-only",), ("--variant", "spi")):
                with self.assertRaises(SystemExit):
                    self.build("--system-keychain", *args)
            with patch.dict(os.environ, GK3_OS="26C5035r"), self.assertRaises(SystemExit):
                self.build("--system-keychain")

    def test_fail_closed_on_recipe_drift(self):
        with patch.object(aks, "ensure_source") as ensure:
            for build, source in (("", aks.OLD_SOURCE), (aks.OLD_BUILD * 2, aks.OLD_SOURCE),
                                  (aks.OLD_BUILD, ""), (aks.OLD_BUILD, aks.OLD_SOURCE * 2)):
                with self.assertRaises(ValueError):
                    aks.stage_keychain(build + source, None)
            ensure.assert_not_called()

    def test_staged_recipe(self):
        original = aks.OLD_BUILD + "\nsources = [" + aks.OLD_SOURCE + "]"
        with tempfile.TemporaryDirectory() as tmp, patch.object(aks, "ensure_source") as ensure, \
                patch.object(aks.subprocess, "check_output", side_effect=[b"source", b"header"]) as read:
            out = Path(tmp)
            probe = out / "KeyStoreProbe.cpp"
            probe.write_bytes(b"// original probe")
            code = aks.stage_keychain(original, out)
            ensure.assert_called_once()
            repo, rev = ensure.call_args.args
            self.assertEqual(repo, "UniXNU/AppleKeyStoreState")
            self.assertRegex(rev, r"^[0-9a-f]{40}$")
            self.assertEqual([c.args[0][-1] for c in read.call_args_list],
                             [rev + ":" + name for name in (aks.DRIVER, aks.HEADER)])
            self.assertEqual(probe.read_bytes(), b"// original probe\n" + aks.HOOKS.read_bytes())
            self.assertNotIn(aks.OLD_BUILD, code)
            self.assertNotIn(aks.OLD_SOURCE, code)
            self.assertIn("check_object(", code)
            compile(code, "bindings.py", "exec")
            self.assertEqual((out / "system-keychain" / aks.DRIVER).read_bytes(), b"source")
            self.assertEqual((out / "system-keychain" / aks.HEADER).read_bytes(), b"header")


if __name__ == "__main__":
    unittest.main()
